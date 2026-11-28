#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <xf86drm.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include "linux-drm-syncobj-v1-client-protocol.h"
#include "single-pixel-buffer-v1-client-protocol.h"
#include "render/dmabuf.h"
#include "types/wlr_commit_deferral.h"

struct fixture {
	struct wl_display *server, *conn;
	struct wl_event_loop *loop;
	struct wl_client *client;
	struct wl_compositor *compositor;
	struct wl_subcompositor *subcompositor;
	struct wp_linux_drm_syncobj_manager_v1 *syncobj;
	struct wp_single_pixel_buffer_manager_v1 *pixel_manager;
};

static void handle_global(void *data, struct wl_registry *registry, uint32_t name,
		const char *interface, uint32_t version) {
	struct fixture *ctx = data;
	if (strcmp(interface, wl_compositor_interface.name) == 0) {
		ctx->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 1);
	} else if (strcmp(interface, wl_subcompositor_interface.name) == 0) {
		ctx->subcompositor = wl_registry_bind(registry, name, &wl_subcompositor_interface, 1);
	} else if (strcmp(interface, wp_linux_drm_syncobj_manager_v1_interface.name) == 0) {
		ctx->syncobj = wl_registry_bind(registry, name,
			&wp_linux_drm_syncobj_manager_v1_interface, 1);
	} else if (strcmp(interface, wp_single_pixel_buffer_manager_v1_interface.name) == 0) {
		ctx->pixel_manager = wl_registry_bind(registry, name,
			&wp_single_pixel_buffer_manager_v1_interface, 1);
	}
}

static void handle_global_remove(void *data, struct wl_registry *registry, uint32_t name) {
}

static const struct wl_registry_listener registry_listener = {
	.global = handle_global,
	.global_remove = handle_global_remove,
};

static void handle_sync(void *data, struct wl_callback *callback, uint32_t serial) {
	*(bool *)data = true;
	wl_callback_destroy(callback);
}

static const struct wl_callback_listener sync_listener = { .done = handle_sync };

static void dispatch(struct fixture *ctx) {
	bool done = false;
	struct wl_callback *callback = wl_display_sync(ctx->conn);
	wl_callback_add_listener(callback, &sync_listener, &done);
	assert(wl_display_flush(ctx->conn) >= 0);
	assert(wl_event_loop_dispatch(ctx->loop, 0) == 0);
	wl_display_flush_clients(ctx->server);
	while (!done) {
		assert(wl_display_dispatch(ctx->conn) >= 0);
	}
}

static struct wlr_surface *server_side_surface(struct fixture *ctx, struct wl_surface *surface) {
	uint32_t id = wl_proxy_get_id((struct wl_proxy *)surface);
	return wlr_surface_from_resource(wl_client_get_object(ctx->client, id));
}

static void check_timeline_point(struct wlr_drm_syncobj_timeline *timeline,
		uint64_t point, bool expected) {
	bool signaled;
	assert(wlr_drm_syncobj_timeline_check(timeline, point,
		DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, &signaled));
	assert(signaled == expected);
}

struct waiter_check {
	struct wlr_drm_syncobj_timeline_waiter waiter;
	bool fired;
};

static void handle_waiter_ready(struct wlr_drm_syncobj_timeline_waiter *waiter) {
	struct waiter_check *check = wl_container_of(waiter, check, waiter);
	check->fired = true;
}

static void test_wait_before_submit(struct wl_event_loop *loop, int fd) {
	struct wlr_drm_syncobj_timeline *timeline = wlr_drm_syncobj_timeline_create(fd);
	assert(timeline);
	struct waiter_check check = {0};
	assert(wlr_drm_syncobj_timeline_waiter_init(&check.waiter, timeline, 1, 0,
		loop, handle_waiter_ready));
	assert(wl_event_loop_dispatch(loop, 0) == 0);
	assert(!check.fired);
	assert(wlr_drm_syncobj_timeline_signal(timeline, 1));
	assert(wl_event_loop_dispatch(loop, 1000) == 0);
	assert(check.fired);
	wlr_drm_syncobj_timeline_waiter_finish(&check.waiter);
	wlr_drm_syncobj_timeline_unref(timeline);
}

// A signaled fence is never pending, so a signaled sync_file lies within any
// other. A descriptor that is no sync_file cannot be compared. Pending fences
// need GPU work and are covered by the hardware probe.
static void test_sync_file_pending_within(int fd) {
	struct wlr_drm_syncobj_timeline *timeline = wlr_drm_syncobj_timeline_create(fd);
	assert(timeline && wlr_drm_syncobj_timeline_signal(timeline, 1));
	int signaled = wlr_drm_syncobj_timeline_export_sync_file(timeline, 1);
	int other = wlr_drm_syncobj_timeline_export_sync_file(timeline, 1);
	int not_sync_file[2];
	assert(signaled >= 0 && other >= 0 && pipe(not_sync_file) == 0);
	assert(sync_file_pending_within(signaled, other));
	assert(!sync_file_pending_within(not_sync_file[0], other));
	assert(!sync_file_pending_within(signaled, not_sync_file[0]));
	close(signaled);
	close(other);
	close(not_sync_file[0]);
	close(not_sync_file[1]);
	wlr_drm_syncobj_timeline_unref(timeline);
}

static void test_explicit_fd_budget(struct fixture *ctx,
		struct wlr_drm_syncobj_timeline *timeline, struct wl_buffer *buffer) {
	int fd = wlr_drm_syncobj_timeline_export(timeline);
	assert(fd >= 0);
	struct wp_linux_drm_syncobj_timeline_v1 *points =
		wp_linux_drm_syncobj_manager_v1_import_timeline(ctx->syncobj, fd);
	close(fd);

	enum { capacity = COMMIT_DEFERRAL_MAX_CLIENT_FDS / 2 };
	struct wl_surface *surfaces[capacity + 1];
	struct wp_linux_drm_syncobj_surface_v1 *sync[capacity + 1];
	for (size_t i = 0; i <= capacity; i++) {
		surfaces[i] = wl_compositor_create_surface(ctx->compositor);
		wl_surface_attach(surfaces[i], buffer, 0, 0);
		wl_surface_commit(surfaces[i]);
		sync[i] = wp_linux_drm_syncobj_manager_v1_get_surface(ctx->syncobj, surfaces[i]);
		uint32_t acquire = 100 + 2 * i;
		wp_linux_drm_syncobj_surface_v1_set_acquire_point(sync[i], points, 0, acquire);
		wp_linux_drm_syncobj_surface_v1_set_release_point(sync[i], points, 0, acquire + 1);
		wl_surface_attach(surfaces[i], buffer, 0, 0);
		wl_surface_commit(surfaces[i]);
		dispatch(ctx);
	}
	size_t waiting = 0;
	for (size_t i = 0; i <= capacity; i++) {
		struct wlr_surface *surface = server_side_surface(ctx, surfaces[i]);
		assert(surface->current.buffer_width == 1);
		waiting += wl_list_length(&surface->cached);
		wp_linux_drm_syncobj_surface_v1_destroy(sync[i]);
		wl_surface_destroy(surfaces[i]);
	}
	assert(waiting == capacity);
	wp_linux_drm_syncobj_timeline_v1_destroy(points);
	dispatch(ctx);
}

struct implicit_gate_check {
	struct wl_listener client_commit;
	struct wlr_surface *surface;
	bool inspected;
};

static void check_implicit_commit(struct wl_listener *listener, void *data) {
	struct implicit_gate_check *check = wl_container_of(listener, check, client_commit);
	enum commit_deferral_gate gate = commit_deferral_gate_surface(check->surface);
	assert(gate == COMMIT_DEFERRAL_GATE_INSPECT || gate == COMMIT_DEFERRAL_GATE_NO_FENCE_API);
	check->inspected = true;
}

static struct wp_linux_drm_syncobj_timeline_v1 *create_timeline(struct fixture *ctx,
		int fd, struct wlr_drm_syncobj_timeline **timeline) {
	*timeline = wlr_drm_syncobj_timeline_create(fd);
	assert(*timeline);
	int sync_fd = wlr_drm_syncobj_timeline_export(*timeline);
	assert(sync_fd >= 0);
	struct wp_linux_drm_syncobj_timeline_v1 *points =
		wp_linux_drm_syncobj_manager_v1_import_timeline(ctx->syncobj, sync_fd);
	close(sync_fd);
	assert(points);
	return points;
}

// Neither acquire of the discarded pair ever signals. A release must not
// satisfy either acquire, so give each point its own timeline.
static void test_discarded_child_acquire(struct fixture *ctx, int fd) {
	enum { PARENT, CHILD, N_SURFACES, FRAMES = COMMIT_DEFERRAL_MAX_OUTSTANDING + 1 };
	struct wl_surface *surfaces[N_SURFACES];
	struct wp_linux_drm_syncobj_surface_v1 *sync[N_SURFACES];
	for (int j = 0; j < N_SURFACES; j++) {
		surfaces[j] = wl_compositor_create_surface(ctx->compositor);
		sync[j] = wp_linux_drm_syncobj_manager_v1_get_surface(ctx->syncobj, surfaces[j]);
	}
	struct wl_subsurface *sub = wl_subcompositor_get_subsurface(ctx->subcompositor,
		surfaces[CHILD], surfaces[PARENT]);
	dispatch(ctx);
	struct wlr_surface *p = server_side_surface(ctx, surfaces[PARENT]);
	struct wlr_surface *c = server_side_surface(ctx, surfaces[CHILD]);
	struct wlr_subsurface *role = wlr_subsurface_try_from_wlr_surface(c);
	assert(role);
	struct wlr_drm_syncobj_timeline *acquire[FRAMES][N_SURFACES], *release[FRAMES][N_SURFACES];
	for (int i = 0; i < FRAMES; i++) {
		wl_subsurface_set_position(sub, i, 0);
		for (int j = CHILD; j >= PARENT; j--) {
			struct wp_linux_drm_syncobj_timeline_v1 *a = create_timeline(ctx, fd, &acquire[i][j]);
			struct wp_linux_drm_syncobj_timeline_v1 *r = create_timeline(ctx, fd, &release[i][j]);
			if (j == CHILD && i != 1) {
				assert(wlr_drm_syncobj_timeline_signal(acquire[i][j], 1));
			}
			wp_linux_drm_syncobj_surface_v1_set_acquire_point(sync[j], a, 0, 1);
			wp_linux_drm_syncobj_surface_v1_set_release_point(sync[j], r, 0, 1);
			struct wl_buffer *buffer = wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(
				ctx->pixel_manager, i, 0, 0, UINT32_MAX);
			wl_surface_attach(surfaces[j], buffer, 0, 0);
			wl_surface_commit(surfaces[j]);
			wl_buffer_destroy(buffer);
			wp_linux_drm_syncobj_timeline_v1_destroy(a);
			wp_linux_drm_syncobj_timeline_v1_destroy(r);
		}
		dispatch(ctx);
	}
	for (int j = 0; j < N_SURFACES; j++) {
		check_timeline_point(release[0][j], 1, false);
		check_timeline_point(release[1][j], 1, true);
		check_timeline_point(acquire[1][j], 1, false);
	}
	for (int i = 0; i < FRAMES; i++) {
		if (i != 1) {
			assert(wlr_drm_syncobj_timeline_signal(acquire[i][PARENT], 1));
			dispatch(ctx);
			assert(role->current.x == i);
		}
	}
	assert(wl_list_empty(&p->cached) && wl_list_empty(&c->cached));
	assert(p->current.seq == FRAMES && c->current.seq == FRAMES);
	wl_subsurface_destroy(sub);
	for (int j = 0; j < N_SURFACES; j++) {
		wp_linux_drm_syncobj_surface_v1_destroy(sync[j]);
		wl_surface_destroy(surfaces[j]);
		for (int i = 0; i < FRAMES; i++) {
			wlr_drm_syncobj_timeline_unref(acquire[i][j]);
			wlr_drm_syncobj_timeline_unref(release[i][j]);
		}
	}
	dispatch(ctx);
}

// Hiding the surface applies at once. The frames before it are dropped with
// their acquire points unsignaled, and their buffers go back to the client.
static void test_unmap_drops_acquires(struct fixture *ctx, int fd) {
	enum { FRAMES = 2 };
	struct wl_surface *surface = wl_compositor_create_surface(ctx->compositor);
	struct wp_linux_drm_syncobj_surface_v1 *sync =
		wp_linux_drm_syncobj_manager_v1_get_surface(ctx->syncobj, surface);
	struct wl_buffer *buffer = wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(
		ctx->pixel_manager, 0, 0, 0, UINT32_MAX);
	struct wlr_drm_syncobj_timeline *acquire[FRAMES + 1], *release[FRAMES + 1];
	for (int i = 0; i <= FRAMES; i++) {
		struct wp_linux_drm_syncobj_timeline_v1 *a = create_timeline(ctx, fd, &acquire[i]);
		struct wp_linux_drm_syncobj_timeline_v1 *r = create_timeline(ctx, fd, &release[i]);
		if (i == 0) {
			assert(wlr_drm_syncobj_timeline_signal(acquire[i], 1));
		}
		wp_linux_drm_syncobj_surface_v1_set_acquire_point(sync, a, 0, 1);
		wp_linux_drm_syncobj_surface_v1_set_release_point(sync, r, 0, 1);
		wl_surface_attach(surface, buffer, 0, 0);
		wl_surface_commit(surface);
		wp_linux_drm_syncobj_timeline_v1_destroy(a);
		wp_linux_drm_syncobj_timeline_v1_destroy(r);
	}
	dispatch(ctx);
	struct wlr_surface *server_surface = server_side_surface(ctx, surface);
	assert(server_surface->current.buffer_width == 1);
	assert(wl_list_length(&server_surface->cached) == FRAMES);

	wl_surface_attach(surface, NULL, 0, 0);
	wl_surface_commit(surface);
	dispatch(ctx);
	assert(server_surface->current.buffer_width == 0);
	assert(wl_list_empty(&server_surface->cached));
	for (int i = 0; i <= FRAMES; i++) {
		check_timeline_point(release[i], 1, true);
		check_timeline_point(acquire[i], 1, i == 0);
		wlr_drm_syncobj_timeline_unref(acquire[i]);
		wlr_drm_syncobj_timeline_unref(release[i]);
	}
	wl_buffer_destroy(buffer);
	wp_linux_drm_syncobj_surface_v1_destroy(sync);
	wl_surface_destroy(surface);
	dispatch(ctx);
}

int main(void) {
#ifdef NDEBUG
	fputs("NDEBUG must be disabled for tests\n", stderr);
	return 1;
#endif
	int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		puts("No DRM render node");
		return 77;
	}
	struct fixture ctx = { .server = wl_display_create() };
	assert(ctx.server);
	ctx.loop = wl_display_get_event_loop(ctx.server);
	if (!wlr_linux_drm_syncobj_manager_v1_create(ctx.server, 1, fd)) {
		puts("DRM syncobj eventfd unavailable");
		wl_display_destroy(ctx.server);
		close(fd);
		return 77;
	}
	test_wait_before_submit(ctx.loop, fd);
	test_sync_file_pending_within(fd);
	assert(wlr_compositor_create(ctx.server, 1, NULL));
	assert(wlr_subcompositor_create(ctx.server));
	assert(wlr_single_pixel_buffer_manager_v1_create(ctx.server));
	int pair[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
	ctx.client = wl_client_create(ctx.server, pair[0]);
	ctx.conn = wl_display_connect_to_fd(pair[1]);
	assert(ctx.client && ctx.conn);
	struct wl_registry *registry = wl_display_get_registry(ctx.conn);
	wl_registry_add_listener(registry, &registry_listener, &ctx);
	dispatch(&ctx);
	assert(ctx.compositor && ctx.subcompositor && ctx.syncobj && ctx.pixel_manager);
	test_discarded_child_acquire(&ctx, fd);
	test_unmap_drops_acquires(&ctx, fd);
	wl_subcompositor_destroy(ctx.subcompositor);

	struct wlr_drm_syncobj_timeline *timeline = wlr_drm_syncobj_timeline_create(fd);
	assert(timeline);
	int syncobj_fd = wlr_drm_syncobj_timeline_export(timeline);
	assert(syncobj_fd >= 0);
	struct wp_linux_drm_syncobj_timeline_v1 *points =
		wp_linux_drm_syncobj_manager_v1_import_timeline(ctx.syncobj, syncobj_fd);
	close(syncobj_fd);

	struct wl_surface *surface = wl_compositor_create_surface(ctx.compositor);
	struct wl_buffer *buffer = wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(
		ctx.pixel_manager, UINT32_MAX, 0, 0, UINT32_MAX);
	struct wp_linux_drm_syncobj_surface_v1 *sync =
		wp_linux_drm_syncobj_manager_v1_get_surface(ctx.syncobj, surface);
	wp_linux_drm_syncobj_surface_v1_set_acquire_point(sync, points, 0, 1);
	wp_linux_drm_syncobj_surface_v1_set_release_point(sync, points, 0, 2);
	wl_surface_attach(surface, buffer, 0, 0);
	wl_surface_commit(surface);
	// These points have not been committed and must not survive rebinding.
	wp_linux_drm_syncobj_surface_v1_set_acquire_point(sync, points, 0, 3);
	wp_linux_drm_syncobj_surface_v1_set_release_point(sync, points, 0, 4);
	wp_linux_drm_syncobj_surface_v1_destroy(sync);
	sync = wp_linux_drm_syncobj_manager_v1_get_surface(ctx.syncobj, surface);
	wl_surface_commit(surface);
	dispatch(&ctx);
	struct wlr_surface *server_surface = server_side_surface(&ctx, surface);
	assert(server_surface->current.buffer_width == 0);
	check_timeline_point(timeline, 2, false);

	assert(wlr_drm_syncobj_timeline_signal(timeline, 1));
	dispatch(&ctx);
	assert(server_surface->current.buffer_width == 1);
	struct wlr_linux_drm_syncobj_surface_v1_state *current =
		wlr_linux_drm_syncobj_v1_get_surface_state(server_surface);
	assert(current && current->acquire_timeline && current->acquire_point == 1);
	wp_linux_drm_syncobj_surface_v1_destroy(sync);
	dispatch(&ctx);
	check_timeline_point(timeline, 2, false);

	// The previous buffer stays in use until replaced by an implicit commit.
	struct implicit_gate_check gate = {
		.client_commit.notify = check_implicit_commit,
		.surface = server_surface,
	};
	wl_signal_add(&server_surface->events.client_commit, &gate.client_commit);
	wl_surface_attach(surface, buffer, 0, 0);
	wl_surface_commit(surface);
	dispatch(&ctx);
	wl_list_remove(&gate.client_commit.link);
	assert(gate.inspected);
	assert(!wlr_linux_drm_syncobj_v1_get_surface_state(server_surface));
	check_timeline_point(timeline, 2, true);
	check_timeline_point(timeline, 4, false);

	// Destroy the surface itself while an explicitly synced frame is waiting.
	sync = wp_linux_drm_syncobj_manager_v1_get_surface(ctx.syncobj, surface);
	wp_linux_drm_syncobj_surface_v1_set_acquire_point(sync, points, 0, 5);
	wp_linux_drm_syncobj_surface_v1_set_release_point(sync, points, 0, 6);
	wl_surface_attach(surface, buffer, 0, 0);
	wl_surface_commit(surface);
	wp_linux_drm_syncobj_surface_v1_destroy(sync);
	wl_surface_destroy(surface);
	dispatch(&ctx);
	check_timeline_point(timeline, 6, true);

	// An already-ready acquire may still be queued behind a compositor lock.
	surface = wl_compositor_create_surface(ctx.compositor);
	dispatch(&ctx);
	server_surface = server_side_surface(&ctx, surface);
	wlr_surface_lock_pending(server_surface);
	sync = wp_linux_drm_syncobj_manager_v1_get_surface(ctx.syncobj, surface);
	assert(wlr_drm_syncobj_timeline_signal(timeline, 7));
	wp_linux_drm_syncobj_surface_v1_set_acquire_point(sync, points, 0, 7);
	wp_linux_drm_syncobj_surface_v1_set_release_point(sync, points, 0, 8);
	wl_surface_attach(surface, buffer, 0, 0);
	wl_surface_commit(surface);
	wp_linux_drm_syncobj_surface_v1_destroy(sync);
	wp_linux_drm_syncobj_timeline_v1_destroy(points);
	dispatch(&ctx);
	check_timeline_point(timeline, 8, false);
	wl_surface_destroy(surface);
	dispatch(&ctx);
	check_timeline_point(timeline, 8, true);
	test_explicit_fd_budget(&ctx, timeline, buffer);
	wl_buffer_destroy(buffer);
	wp_single_pixel_buffer_manager_v1_destroy(ctx.pixel_manager);
	wp_linux_drm_syncobj_manager_v1_destroy(ctx.syncobj);
	dispatch(&ctx);
	wlr_drm_syncobj_timeline_unref(timeline);
	close(fd);
	wl_registry_destroy(registry);
	wl_compositor_destroy(ctx.compositor);
	wl_display_disconnect(ctx.conn);
	wl_display_destroy_clients(ctx.server);
	wl_display_destroy(ctx.server);
	return 0;
}
