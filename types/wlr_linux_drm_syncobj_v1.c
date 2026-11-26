#include <assert.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/util/log.h>
#include <xf86drm.h>
#include "config.h"
#include "linux-drm-syncobj-v1-protocol.h"
#include "render/dmabuf.h"
#include "render/drm_syncobj_merger.h"
#include "types/wlr_commit_deferral.h"
#include "types/wlr_linux_drm_syncobj_v1.h"

#define LINUX_DRM_SYNCOBJ_V1_VERSION 1

struct wlr_linux_drm_syncobj_surface_v1 {
	struct wl_resource *resource;
	struct wlr_surface *surface;
	struct wlr_linux_drm_syncobj_surface_v1_state pending, current;

	struct wlr_addon addon;
	struct wlr_surface_synced synced;

	struct wl_listener client_commit;
};

struct wlr_linux_drm_syncobj_surface_v1_commit {
	struct wlr_surface *surface;
	struct wlr_drm_syncobj_timeline_waiter waiter;
	uint32_t cached_seq;

	// The point being waited on. The waiter keeps its copy private, and both
	// the deferral's early-apply hook and its readiness handler re-check it.
	struct wlr_drm_syncobj_timeline *timeline;
	uint64_t point;

	// Whether this commit is being held until the acquire point signals
	// (deferral enabled) rather than until it merely materializes (upstream
	// behaviour, WLR_COMMIT_FENCE_DEFERRAL=0).
	bool deferred;
	// Only started when deferred.
	struct commit_deferral deferral;
	bool destroying;

	struct wl_listener surface_destroy;
};

static const struct wp_linux_drm_syncobj_manager_v1_interface manager_impl;
static const struct wp_linux_drm_syncobj_timeline_v1_interface timeline_impl;
static const struct wp_linux_drm_syncobj_surface_v1_interface surface_impl;

static struct wlr_linux_drm_syncobj_manager_v1 *manager_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&wp_linux_drm_syncobj_manager_v1_interface, &manager_impl));
	return wl_resource_get_user_data(resource);
}

static struct wlr_drm_syncobj_timeline *timeline_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&wp_linux_drm_syncobj_timeline_v1_interface, &timeline_impl));
	return wl_resource_get_user_data(resource);
}

// Returns NULL if the syncobj surface is inert
static struct wlr_linux_drm_syncobj_surface_v1 *surface_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&wp_linux_drm_syncobj_surface_v1_interface, &surface_impl));
	return wl_resource_get_user_data(resource);
}

static void timeline_handle_resource_destroy(struct wl_resource *resource) {
	struct wlr_drm_syncobj_timeline *timeline = timeline_from_resource(resource);
	wlr_drm_syncobj_timeline_unref(timeline);
}

static void timeline_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wp_linux_drm_syncobj_timeline_v1_interface timeline_impl = {
	.destroy = timeline_handle_destroy,
};

static void surface_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void surface_handle_set_acquire_point(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *timeline_resource,
		uint32_t point_hi, uint32_t point_lo) {
	struct wlr_linux_drm_syncobj_surface_v1 *surface =
		surface_from_resource(resource);
	if (surface == NULL) {
		wl_resource_post_error(resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_SURFACE,
			"The surface has been destroyed");
		return;
	}

	struct wlr_drm_syncobj_timeline *timeline =
		timeline_from_resource(timeline_resource);
	uint64_t point = (uint64_t)point_hi << 32 | point_lo;

	wlr_drm_syncobj_timeline_unref(surface->pending.acquire_timeline);
	surface->pending.acquire_timeline = wlr_drm_syncobj_timeline_ref(timeline);
	surface->pending.acquire_point = point;
}

static void surface_handle_set_release_point(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *timeline_resource,
		uint32_t point_hi, uint32_t point_lo) {
	struct wlr_linux_drm_syncobj_surface_v1 *surface =
		surface_from_resource(resource);
	if (surface == NULL) {
		wl_resource_post_error(resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_SURFACE,
			"The surface has been destroyed");
		return;
	}

	struct wlr_drm_syncobj_timeline *timeline =
		timeline_from_resource(timeline_resource);
	uint64_t point = (uint64_t)point_hi << 32 | point_lo;

	wlr_drm_syncobj_timeline_unref(surface->pending.release_timeline);
	surface->pending.release_timeline = wlr_drm_syncobj_timeline_ref(timeline);
	surface->pending.release_point = point;
}

static const struct wp_linux_drm_syncobj_surface_v1_interface surface_impl = {
	.destroy = surface_handle_destroy,
	.set_acquire_point = surface_handle_set_acquire_point,
	.set_release_point = surface_handle_set_release_point,
};

static bool surface_state_reset(struct wlr_linux_drm_syncobj_surface_v1_state *state) {
	wlr_drm_syncobj_timeline_unref(state->acquire_timeline);
	wlr_drm_syncobj_timeline_unref(state->release_timeline);
	bool ok = wlr_drm_syncobj_merger_unref(state->release_merger);
	*state = (struct wlr_linux_drm_syncobj_surface_v1_state){0};
	return ok;
}

static void surface_synced_finish_state(void *state) {
	surface_state_reset(state);
}

static void surface_handle_resource_destroy(struct wl_resource *resource) {
	struct wlr_linux_drm_syncobj_surface_v1 *surface =
		surface_from_resource(resource);
	if (surface == NULL) {
		return;
	}

	// Only uncommitted points belong to the destroyed protocol object.
	// Cached and current points stay with the wl_surface buffer they describe.
	surface->resource = NULL;
	surface_state_reset(&surface->pending);
}

static void surface_addon_handle_surface_destroy(struct wlr_addon *addon) {
	struct wlr_linux_drm_syncobj_surface_v1 *surface =
		wl_container_of(addon, surface, addon);
	wl_list_remove(&surface->client_commit.link);
	wlr_addon_finish(&surface->addon);
	wlr_surface_synced_finish(&surface->synced);
	if (surface->resource != NULL) {
		wl_resource_set_user_data(surface->resource, NULL);
	}
	free(surface);
}

static const struct wlr_addon_interface surface_addon_impl = {
	.name = "wp_linux_drm_syncobj_surface_v1",
	.destroy = surface_addon_handle_surface_destroy,
};

static void surface_synced_move_state(void *_dst, void *_src) {
	struct wlr_linux_drm_syncobj_surface_v1_state *dst = _dst, *src = _src;
	if (!src->committed) {
		// ignore commits that did not attach a buffer
		return;
	}
	surface_synced_finish_state(dst);
	*dst = *src;
	*src = (struct wlr_linux_drm_syncobj_surface_v1_state){0};
}

static const struct wlr_surface_synced_impl surface_synced_impl = {
	.state_size = sizeof(struct wlr_linux_drm_syncobj_surface_v1_state),
	.finish_state = surface_synced_finish_state,
	.move_state = surface_synced_move_state,
};

static void manager_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static struct wlr_linux_drm_syncobj_surface_v1 *surface_from_wlr_surface(
		struct wlr_surface *wlr_surface) {
	struct wlr_addon *addon =
		wlr_addon_find(&wlr_surface->addons, NULL, &surface_addon_impl);
	if (addon == NULL) {
		return NULL;
	}
	struct wlr_linux_drm_syncobj_surface_v1 *surface =
		wl_container_of(addon, surface, addon);
	return surface;
}

static void surface_commit_destroy(struct wlr_linux_drm_syncobj_surface_v1_commit *commit) {
	if (commit == NULL) {
		return;
	}
	if (commit->destroying) {
		// commit_deferral_finish() below applies the commit, which runs
		// compositor code; if that destroys the surface our destroy listener
		// re-enters here. Everything is already detached at that point, so
		// there is nothing left to do but let the outer call finish.
		return;
	}
	commit->destroying = true;

	// Detach every way back into this commit *before* unlocking, for the same
	// reason.
	wl_list_remove(&commit->surface_destroy.link);
	wlr_drm_syncobj_timeline_waiter_finish(&commit->waiter);

	// Only now that nothing can call back in to check the point again.
	wlr_drm_syncobj_timeline_unref(commit->timeline);
	commit->timeline = NULL;

	// Releasing this update can make its entire transaction runnable.
	commit_deferral_finish(&commit->deferral, commit->surface,
		commit->cached_seq);
	free(commit);
}

// Has the acquire point actually signalled? Deliberately asked again rather
// than inferred from being called: an unmaterialized point reads as
// unsignalled here, and the eventfd the waiter watches runs its callback on
// HANGUP and ERROR too.
static bool surface_commit_acquire_signalled(
		struct wlr_linux_drm_syncobj_surface_v1_commit *commit) {
	bool signalled = false;
	if (!wlr_drm_syncobj_timeline_check(commit->timeline, commit->point,
			DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, &signalled)) {
		return false;
	}
	return signalled;
}

bool linux_drm_syncobj_v1_has_surface_resource(struct wlr_surface *wlr_surface) {
	struct wlr_linux_drm_syncobj_surface_v1 *surface =
		surface_from_wlr_surface(wlr_surface);
	return surface && surface->resource;
}

void linux_drm_syncobj_v1_discard_buffer(struct wlr_surface *surface,
		struct wlr_surface_state *state) {
	struct wlr_linux_drm_syncobj_surface_v1 *syncobj_surface =
		surface_from_wlr_surface(surface);
	if (syncobj_surface == NULL) {
		return;
	}
	struct wlr_linux_drm_syncobj_surface_v1_state *points =
		wlr_surface_synced_get_state(&syncobj_surface->synced, state);
	struct wl_client *client = wl_resource_get_client(surface->resource);
	if (!surface_state_reset(points)) {
		commit_deferral_post_client_error(client,
			"failed to signal the release point of a discarded buffer");
	}
}

static void surface_commit_drop_buffer(
		struct wlr_linux_drm_syncobj_surface_v1_commit *commit) {
	struct wlr_buffer *buffer = commit_deferral_take_discarded_buffer(
		commit->surface, commit->cached_seq);
	surface_commit_destroy(commit);
	wlr_buffer_unlock(buffer);
}

static void surface_commit_handle_waiter_ready(struct wlr_drm_syncobj_timeline_waiter *waiter) {
	struct wlr_linux_drm_syncobj_surface_v1_commit *commit =
		wl_container_of(waiter, commit, waiter);

	// Without deferral this is upstream's materialization wait, and upstream's
	// contract is that the commit applies once the callback runs.
	if (!commit->deferred) {
		surface_commit_destroy(commit);
		return;
	}

	// With deferral it is a signal wait, and the callback running is not proof
	// of one: wlr_drm_syncobj_timeline_waiter runs it on eventfd HANGUP and
	// ERROR as well, and a failed read of the eventfd is only logged. Applying
	// on any of those would hand the compositor's render job the very
	// dependency this defers.
	if (!surface_commit_acquire_signalled(commit)) {
		wlr_log(WLR_ERROR, "Acquire point wait for a deferred commit completed "
			"without the point signalling; dropping the buffer (surface %p)",
			(void *)commit->surface);
		surface_commit_drop_buffer(commit);
		return;
	}

	surface_commit_destroy(commit);
}

// A repaint is about to start on an output this surface is on. If the acquire
// point has signalled since the last dispatch, apply now so the new content
// joins this repaint rather than the next one. If it has not — including if it
// has not even materialized — keep deferring: applying here is precisely how
// the compositor's render job would pick the client's fence back up as a
// dependency.
static void surface_commit_apply_if_ready(struct commit_deferral *deferral) {
	struct wlr_linux_drm_syncobj_surface_v1_commit *commit =
		wl_container_of(deferral, commit, deferral);

	if (!surface_commit_acquire_signalled(commit)) {
		return;
	}

	surface_commit_destroy(commit);
}

// This commit is over one of the deferral budgets. Drop its buffer and let the
// rest of its state apply.
static void surface_commit_coalesce(struct commit_deferral *deferral) {
	struct wlr_linux_drm_syncobj_surface_v1_commit *commit =
		wl_container_of(deferral, commit, deferral);
	surface_commit_drop_buffer(commit);
}

static void surface_commit_handle_surface_destroy(struct wl_listener *listener,
		void *data) {
	struct wlr_linux_drm_syncobj_surface_v1_commit *commit =
		wl_container_of(listener, commit, surface_destroy);

	// A deferred commit must not be applied here. Destroying it releases the
	// cached-state locks, which applies the commit, and the acquire point has
	// not signalled — the surface being torn down does not change what that
	// hands the compositor's render job. wlr_surface.events.destroy promises no
	// ordering, so counting on a scene node having detached first would be
	// counting on luck. Drop the buffer instead; the acquire point goes with
	// it, the release point is signalled so the client gets its buffer back,
	// and the rest of the state applies with nothing left to wait on.
	//
	// A commit that was never deferred is upstream's materialization wait, and
	// upstream applies it here. Leave that alone.
	if (commit->deferred) {
		surface_commit_drop_buffer(commit);
		return;
	}

	surface_commit_destroy(commit);
}

// Hold the surface commit back until its acquire point is usable.
//
// Upstream's bar is materialization: the point has a fence, so it can be
// exported as a sync file and handed to the renderer or to KMS, which then do
// the waiting. That is what makes a slow client able to freeze the desktop —
// the wait lands in the compositor's render job, the DRM scheduler stops
// picking the compositor's entity while its head job has an unmet dependency,
// and repaints for every other output queue up behind it.
//
// With deferral enabled (the default) the bar is instead that the point has
// actually signalled, so nothing the compositor submits ever refers to the
// client's unfinished work. The surface keeps showing its previous buffer
// until then.
static bool lock_surface_commit(struct wlr_linux_drm_syncobj_surface_v1 *surface,
		struct wlr_drm_syncobj_timeline *timeline, uint64_t point) {
	bool defer = commit_fence_deferral_enabled();

	// A zero-timeout signal check needs WAIT_FOR_SUBMIT to accept points whose
	// fence hasn't materialized yet; the eventfd waiter handles unsubmitted
	// points natively with flags == 0. Without deferral both checks are for
	// materialization only.
	uint32_t check_flags = defer ?
		DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT :
		DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE;
	uint32_t waiter_flags = defer ?
		0 : DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE;

	bool already_ready = false;
	if (!wlr_drm_syncobj_timeline_check(timeline, point, check_flags,
			&already_ready)) {
		return false;
	} else if (already_ready) {
		return true;
	}

	struct wlr_linux_drm_syncobj_surface_v1_commit *commit = calloc(1, sizeof(*commit));
	if (commit == NULL) {
		return false;
	}
	commit_deferral_init(&commit->deferral);

	struct wl_client *client = wl_resource_get_client(surface->resource);
	struct wl_display *display = wl_client_get_display(client);
	struct wl_event_loop *loop = wl_display_get_event_loop(display);
	if (!wlr_drm_syncobj_timeline_waiter_init(&commit->waiter, timeline, point,
			waiter_flags, loop, surface_commit_handle_waiter_ready)) {
		free(commit);
		return false;
	}

	commit->surface = surface->surface;
	// Owned for as long as this commit can be asked whether its point signalled;
	// see the field's declaration.
	commit->timeline = wlr_drm_syncobj_timeline_ref(timeline);
	commit->point = point;
	commit->deferred = defer;
	commit->cached_seq = wlr_surface_lock_pending(surface->surface);

	commit->surface_destroy.notify = surface_commit_handle_surface_destroy;
	wl_signal_add(&surface->surface->events.destroy, &commit->surface_destroy);

	// Only a deferral is registered. A materialization wait is upstream's own
	// behaviour and is left exactly alone: it has no early-apply to gain, and
	// nothing may cut it short, because a point that has not materialized
	// cannot be exported as a sync file at all — Vulkan would submit without
	// the wait semaphore and sample unfinished GPU work, GLES2 would drop the
	// texture, and the atomic commit would be rejected.
	//
	// This may coalesce a deferral of the same surface or client — including
	// this one, which frees `commit`. Nothing may touch it afterwards.
	if (defer) {
		commit_deferral_start(&commit->deferral, surface->surface,
			commit->cached_seq, (struct commit_deferral_cost){
				.bytes = commit_deferral_buffer_bytes(surface->surface->pending.buffer),
				.fds = COMMIT_DEFERRAL_FDS_PER_WATCH,
			}, surface_commit_apply_if_ready, surface_commit_coalesce);
	}

	return true;
}

static void surface_handle_client_commit(struct wl_listener *listener,
		void *data) {
	struct wlr_linux_drm_syncobj_surface_v1 *surface =
		wl_container_of(listener, surface, client_commit);

	surface->pending.committed =
		surface->surface->pending.committed & WLR_SURFACE_STATE_BUFFER;
	if (surface->resource == NULL) {
		// An implicit attachment replaces the current buffer's explicit
		// points when it applies. Bufferless commits keep those points.
		return;
	}

	if (surface->pending.acquire_timeline != NULL &&
			surface->surface->pending.buffer == NULL) {
		wlr_surface_reject_pending(surface->surface, surface->resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_BUFFER,
			"Acquire point set but no buffer attached");
		return;
	}
	if (surface->pending.release_timeline != NULL &&
			surface->surface->pending.buffer == NULL) {
		wlr_surface_reject_pending(surface->surface, surface->resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_BUFFER,
			"Release point set but no buffer attached");
		return;
	}

	if (surface->pending.acquire_timeline == NULL &&
			surface->surface->pending.buffer != NULL) {
		wlr_surface_reject_pending(surface->surface, surface->resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_ACQUIRE_POINT,
			"Buffer attached but no acquire point set");
		return;
	}
	if (surface->pending.release_timeline == NULL &&
			surface->surface->pending.buffer != NULL) {
		wlr_surface_reject_pending(surface->surface, surface->resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_RELEASE_POINT,
			"Buffer attached but no release point set");
		return;
	}

	if (surface->pending.acquire_timeline != NULL &&
			surface->pending.release_timeline != NULL &&
			surface->pending.acquire_timeline == surface->pending.release_timeline &&
			surface->pending.acquire_point >= surface->pending.release_point) {
		wlr_surface_reject_pending(surface->surface, surface->resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_CONFLICTING_POINTS,
			"Acquire and release points conflict");
		return;
	}

	// The release belongs to this submission even if another constraint
	// keeps it cached until the wl_surface is destroyed.
	if (surface->pending.release_timeline != NULL) {
		surface->pending.release_merger = wlr_drm_syncobj_merger_create(
			surface->pending.release_timeline, surface->pending.release_point);
		if (surface->pending.release_merger == NULL) {
			wl_resource_post_no_memory(surface->resource);
			commit_deferral_discard_pending(surface->surface);
			return;
		}
	}

	if (surface->pending.acquire_timeline != NULL && !lock_surface_commit(
			surface, surface->pending.acquire_timeline, surface->pending.acquire_point)) {
		// Fail closed. The commit could not be held back, so it would otherwise
		// go on to the renderer with an acquire point that has not signalled —
		// or has not even materialized, which cannot be exported as a sync file
		// at all. Rejecting keeps the pending state out of the commit path
		// entirely; the no-memory error is fatal to the client regardless, so
		// there is nothing left to be gentle about.
		wl_resource_post_no_memory(surface->resource);
		// Deferral-only. Upstream posts the error and returns, leaving the
		// pending state alone, and WLR_COMMIT_FENCE_DEFERRAL=0 promises exactly
		// upstream. With deferral on, the commit could not be held back, so the
		// buffer must not go on to the renderer carrying an acquire point that
		// has not signalled.
		if (commit_fence_deferral_enabled()) {
			commit_deferral_discard_pending(surface->surface);
		}
		return;
	}
}

static struct wlr_linux_drm_syncobj_surface_v1 *surface_create(
		struct wlr_surface *wlr_surface) {
	struct wlr_linux_drm_syncobj_surface_v1 *surface = calloc(1, sizeof(*surface));
	if (surface == NULL) {
		return NULL;
	}
	if (!wlr_surface_synced_init(&surface->synced, wlr_surface,
			&surface_synced_impl, &surface->pending, &surface->current)) {
		free(surface);
		return NULL;
	}
	surface->surface = wlr_surface;
	surface->client_commit.notify = surface_handle_client_commit;
	wl_signal_add(&wlr_surface->events.client_commit, &surface->client_commit);
	wlr_addon_init(&surface->addon, &wlr_surface->addons, NULL, &surface_addon_impl);
	return surface;
}

static void manager_handle_get_surface(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *surface_resource) {
	struct wlr_surface *wlr_surface = wlr_surface_from_resource(surface_resource);
	struct wlr_linux_drm_syncobj_surface_v1 *surface = surface_from_wlr_surface(wlr_surface);
	if (surface != NULL && surface->resource != NULL) {
		wl_resource_post_error(resource,
			WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_SURFACE_EXISTS,
			"wp_linux_drm_syncobj_surface_v1 already created for this surface");
		return;
	}
	if (surface == NULL) {
		surface = surface_create(wlr_surface);
		if (surface == NULL) {
			wl_resource_post_no_memory(resource);
			return;
		}
	}
	surface->resource = wl_resource_create(client,
		&wp_linux_drm_syncobj_surface_v1_interface, wl_resource_get_version(resource), id);
	if (surface->resource == NULL) {
		wl_resource_post_no_memory(resource);
		return;
	}
	wl_resource_set_implementation(surface->resource,
		&surface_impl, surface, surface_handle_resource_destroy);
}

static void manager_handle_import_timeline(struct wl_client *client,
		struct wl_resource *resource, uint32_t id, int drm_syncobj_fd) {
	struct wlr_linux_drm_syncobj_manager_v1 *manager =
		manager_from_resource(resource);

	struct wlr_drm_syncobj_timeline *timeline =
		wlr_drm_syncobj_timeline_import(manager->drm_fd, drm_syncobj_fd);
	close(drm_syncobj_fd);
	if (timeline == NULL) {
		wl_resource_post_error(resource,
			WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_INVALID_TIMELINE,
			"Failed to import drm_syncobj timeline");
		return;
	}

	uint32_t version = wl_resource_get_version(resource);
	struct wl_resource *timeline_resource = wl_resource_create(client,
		&wp_linux_drm_syncobj_timeline_v1_interface, version, id);
	if (timeline_resource == NULL) {
		wlr_drm_syncobj_timeline_unref(timeline);
		wl_resource_post_no_memory(resource);
		return;
	}
	wl_resource_set_implementation(timeline_resource,
		&timeline_impl, timeline, timeline_handle_resource_destroy);
}

static const struct wp_linux_drm_syncobj_manager_v1_interface manager_impl = {
	.destroy = manager_handle_destroy,
	.get_surface = manager_handle_get_surface,
	.import_timeline = manager_handle_import_timeline,
};

static void manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_linux_drm_syncobj_manager_v1 *manager = data;

	struct wl_resource *resource = wl_resource_create(client,
		&wp_linux_drm_syncobj_manager_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &manager_impl, manager, NULL);
}

static void handle_display_destroy(struct wl_listener *listener, void *data) {
	struct wlr_linux_drm_syncobj_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	close(manager->drm_fd);
	free(manager);
}

static bool check_syncobj_eventfd(int drm_fd) {
	if (!HAVE_EVENTFD) {
		return false;
	}

	uint64_t value = 0;
	if (drmGetCap(drm_fd, DRM_CAP_SYNCOBJ_TIMELINE, &value) != 0 || value == 0) {
		return false;
	}

	// Try waiting with invalid syncobj should fail with ENOENT
	struct drm_syncobj_eventfd syncobj_eventfd = {
		.handle = 0,
		.fd = -1,
	};
	return drmIoctl(drm_fd, DRM_IOCTL_SYNCOBJ_EVENTFD, &syncobj_eventfd) != 0 && errno == ENOENT;
}

struct wlr_linux_drm_syncobj_manager_v1 *wlr_linux_drm_syncobj_manager_v1_create(
		struct wl_display *display, uint32_t version, int drm_fd) {
	assert(version <= LINUX_DRM_SYNCOBJ_V1_VERSION);

	if (!HAVE_LINUX_SYNC_FILE) {
		wlr_log(WLR_INFO, "Linux sync_file unavailable, disabling linux-drm-syncobj-v1");
		return NULL;
	}

	if (!check_syncobj_eventfd(drm_fd)) {
		wlr_log(WLR_INFO, "DRM syncobj eventfd unavailable, disabling linux-drm-syncobj-v1");
		return NULL;
	}

	struct wlr_linux_drm_syncobj_manager_v1 *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		return NULL;
	}

	manager->drm_fd = fcntl(drm_fd, F_DUPFD_CLOEXEC, 0);
	if (manager->drm_fd < 0) {
		goto error_manager;
	}

	manager->global = wl_global_create(display,
		&wp_linux_drm_syncobj_manager_v1_interface,
		version, manager, manager_bind);
	if (manager->global == NULL) {
		goto error_drm_fd;
	}

	manager->display_destroy.notify = handle_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;

error_drm_fd:
	close(manager->drm_fd);
error_manager:
	free(manager);
	return NULL;
}

struct wlr_linux_drm_syncobj_surface_v1_state *
wlr_linux_drm_syncobj_v1_get_surface_state(struct wlr_surface *wlr_surface) {
	struct wlr_linux_drm_syncobj_surface_v1 *surface =
		surface_from_wlr_surface(wlr_surface);
	if (surface == NULL || (surface->resource == NULL &&
			surface->current.acquire_timeline == NULL)) {
		return NULL;
	}
	return &surface->current;
}

struct release_signaller {
	struct wlr_drm_syncobj_merger *merger;
	struct wl_listener buffer_release;
};

static void release_signaller_handle_buffer_release(struct wl_listener *listener, void *data) {
	struct release_signaller *signaller = wl_container_of(listener, signaller, buffer_release);

	wlr_drm_syncobj_merger_unref(signaller->merger);
	wl_list_remove(&signaller->buffer_release.link);
	free(signaller);
}

bool wlr_linux_drm_syncobj_v1_state_signal_release_with_buffer(
		struct wlr_linux_drm_syncobj_surface_v1_state *state, struct wlr_buffer *buffer) {
	assert(buffer->n_locks > 0);
	if (state->release_merger == NULL) {
		// This can happen if an existing surface with a buffer has a
		// syncobj_surface_v1_state created but no new buffer with release
		// timeline committed.
		return true;
	}

	struct release_signaller *signaller = calloc(1, sizeof(*signaller));
	if (signaller == NULL) {
		return false;
	}

	signaller->merger = wlr_drm_syncobj_merger_ref(state->release_merger);
	signaller->buffer_release.notify = release_signaller_handle_buffer_release;
	wl_signal_add(&buffer->events.release, &signaller->buffer_release);

	return true;
}

bool wlr_linux_drm_syncobj_v1_state_add_release_point(
		struct wlr_linux_drm_syncobj_surface_v1_state *state,
		struct wlr_drm_syncobj_timeline *release_timeline, uint64_t release_point,
		struct wl_event_loop *event_loop) {
	if (state->release_merger == NULL) {
		// This can happen if an existing surface with a buffer has a
		// syncobj_surface_v1_state created but no new buffer with release
		// timeline committed.
		return true;
	}
	return wlr_drm_syncobj_merger_add(state->release_merger,
		release_timeline, release_point, event_loop);
}

bool wlr_linux_drm_syncobj_v1_state_add_release_from_implicit_sync(
		struct wlr_linux_drm_syncobj_surface_v1_state *state,
		struct wlr_buffer *buffer, struct wl_event_loop *event_loop) {
	if (state->release_merger == NULL) {
		return true;
	}
	return wlr_drm_syncobj_merger_add_dmabuf(state->release_merger, buffer, event_loop);
}
