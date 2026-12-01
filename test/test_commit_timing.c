// Test the commit hold rule directly and exercise commit-timing-v1 over
// a socketpair with a real Wayland client.
#include <assert.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/types/wlr_commit_timing_v1.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/util/log.h>

#include "commit-timing-v1-client-protocol.h"
#include "types/wlr_commit_deferral.h"
#include "types/wlr_commit_timing_v1.h"
#include "util/time.h"

static void test_hold(void) {
	// Even a sub-microsecond future target is a lower bound.
	assert(commit_timing_should_hold(1001, 1000, false));
	assert(commit_timing_should_hold(101000, 1000, false));
	assert(!commit_timing_should_hold(1000, 1000, false));
	assert(!commit_timing_should_hold(999, 1000, false));
	assert(commit_timing_should_hold(999, 1000, true));
}

// --- protocol tests ----------------------------------------------------------
//
// Both ends of a connection run in this process, libwayland-server on one end
// of a socketpair and libwayland-client on the other, as in
// test_commit_deferral.c. Each test gets its own client, because a protocol
// error closes it. Timing assertions check order and "not before release"
// only: test runs are scheduled in idle CPU slices, so a release may be late
// by any amount.

#define MSEC INT64_C(1000000)
#define USEC INT64_C(1000)
#define DEADLINE (500 * MSEC)

static struct wl_display *ct_server;
static struct wl_event_loop *ct_loop;
static struct wlr_backend *ct_backend;
static struct wlr_commit_timing_manager_v1 *ct_manager;
static struct wlr_surface *ct_new_surface;
static struct wlr_commit_timer_v1 *ct_new_timer;
// Incremented before every server dispatch, so that commits applied by one
// dispatch can be told apart from commits applied by separate ones.
static int ct_dispatch_no;

struct ct {
	struct wl_client *client;
	struct wl_display *conn;
	struct wl_registry *registry;
	struct wl_compositor *compositor;
	struct wl_subcompositor *subcompositor;
	struct wp_commit_timing_manager_v1 *manager;
};

static void ct_handle_new_surface(struct wl_listener *listener, void *data) {
	ct_new_surface = data;
}

static struct wl_listener ct_new_surface_listener = {
	.notify = ct_handle_new_surface,
};

static void ct_handle_new_timer(struct wl_listener *listener, void *data) {
	struct wlr_commit_timing_manager_v1_new_timer_event *event = data;
	ct_new_timer = event->timer;
}

static struct wl_listener ct_new_timer_listener = {
	.notify = ct_handle_new_timer,
};

static void ct_handle_registry_global(void *data, struct wl_registry *registry,
		uint32_t name, const char *interface, uint32_t version) {
	struct ct *ct = data;
	if (strcmp(interface, wl_compositor_interface.name) == 0) {
		// Version 3 brings wl_surface.set_buffer_scale, the state these
		// commits carry.
		ct->compositor = wl_registry_bind(registry, name,
			&wl_compositor_interface, 4);
	} else if (strcmp(interface, wl_subcompositor_interface.name) == 0) {
		ct->subcompositor = wl_registry_bind(registry, name,
			&wl_subcompositor_interface, 1);
	} else if (strcmp(interface, wp_commit_timing_manager_v1_interface.name) == 0) {
		ct->manager = wl_registry_bind(registry, name,
			&wp_commit_timing_manager_v1_interface, 1);
	}
}

static void ct_handle_registry_global_remove(void *data,
		struct wl_registry *registry, uint32_t name) {
}

static const struct wl_registry_listener ct_registry_listener = {
	.global = ct_handle_registry_global,
	.global_remove = ct_handle_registry_global_remove,
};

static void ct_dispatch_server(int timeout_ms) {
	ct_dispatch_no++;
	wl_event_loop_dispatch(ct_loop, timeout_ms);
	wl_display_flush_clients(ct_server);
}

// Carry both directions forward without blocking: requests out, server
// dispatch, events back.
static void ct_pump(struct ct *ct) {
	for (int i = 0; i < 4; i++) {
		wl_display_flush(ct->conn);
		ct_dispatch_server(0);

		while (wl_display_prepare_read(ct->conn) != 0) {
			assert(wl_display_dispatch_pending(ct->conn) >= 0);
		}
		struct pollfd pfd = {
			.fd = wl_display_get_fd(ct->conn),
			.events = POLLIN,
		};
		if (poll(&pfd, 1, 0) > 0) {
			assert(wl_display_read_events(ct->conn) == 0);
		} else {
			wl_display_cancel_read(ct->conn);
		}
		assert(wl_display_dispatch_pending(ct->conn) >= 0);
	}
	assert(wl_display_get_error(ct->conn) == 0);
}

static void ct_connect(struct ct *ct) {
	*ct = (struct ct){0};
	int sv[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	ct->client = wl_client_create(ct_server, sv[0]);
	ct->conn = wl_display_connect_to_fd(sv[1]);
	assert(ct->client != NULL && ct->conn != NULL);
	ct->registry = wl_display_get_registry(ct->conn);
	wl_registry_add_listener(ct->registry, &ct_registry_listener, ct);
	ct_pump(ct);
	assert(ct->compositor != NULL && ct->subcompositor != NULL &&
		ct->manager != NULL);
}

// The caller destroys its own surface and timer proxies first. The server side
// is torn down by the client disconnecting.
static void ct_disconnect(struct ct *ct) {
	wp_commit_timing_manager_v1_destroy(ct->manager);
	wl_subcompositor_destroy(ct->subcompositor);
	wl_compositor_destroy(ct->compositor);
	wl_registry_destroy(ct->registry);
	wl_display_disconnect(ct->conn);
	// The server notices the hangup on its next dispatch and destroys the
	// client with every surface it still had.
	ct_dispatch_server(0);
}

// Expect the next server dispatch to send a protocol error to this client.
static void ct_expect_error(struct ct *ct, const struct wl_interface *interface,
		uint32_t code) {
	assert(wl_display_flush(ct->conn) >= 0);
	ct_dispatch_server(0);
	struct pollfd pfd = { .fd = wl_display_get_fd(ct->conn), .events = POLLIN };
	assert(poll(&pfd, 1, 0) == 1);
	assert(wl_display_dispatch(ct->conn) == -1);
	const struct wl_interface *got = NULL;
	assert(wl_display_get_protocol_error(ct->conn, &got, NULL) == code);
	assert(got == interface);
}

// What the server applies on the watched surface, in order.
struct ct_apply {
	uint32_t seq;
	int32_t scale;
	int64_t time;
	int dispatch_no;
};

static struct {
	struct wlr_surface *surface;
	struct wl_listener commit;
	struct wl_listener destroy;
	struct ct_apply applies[16];
	size_t n;
} ct_watch;

static void ct_watch_handle_commit(struct wl_listener *listener, void *data) {
	assert(ct_watch.n < sizeof(ct_watch.applies) / sizeof(ct_watch.applies[0]));
	ct_watch.applies[ct_watch.n++] = (struct ct_apply){
		.seq = ct_watch.surface->current.seq,
		.scale = ct_watch.surface->current.scale,
		.time = get_current_time_nsec(),
		.dispatch_no = ct_dispatch_no,
	};
}

static void ct_watch_handle_destroy(struct wl_listener *listener, void *data) {
	wl_list_remove(&ct_watch.commit.link);
	wl_list_remove(&ct_watch.destroy.link);
	ct_watch.surface = NULL;
}

// Create a surface with a commit timer, and watch the surface's commits.
static struct wl_surface *ct_create_timed_surface(struct ct *ct,
		struct wp_commit_timer_v1 **timer) {
	// The previous test's surface must be gone, or its listeners would be
	// reused below.
	assert(ct_watch.surface == NULL);
	ct_new_surface = NULL;
	ct_new_timer = NULL;
	struct wl_surface *surface = wl_compositor_create_surface(ct->compositor);
	*timer = wp_commit_timing_manager_v1_get_timer(ct->manager, surface);
	ct_pump(ct);
	assert(ct_new_surface != NULL && ct_new_timer != NULL);

	ct_watch.surface = ct_new_surface;
	ct_watch.n = 0;
	ct_watch.commit.notify = ct_watch_handle_commit;
	wl_signal_add(&ct_new_surface->events.commit, &ct_watch.commit);
	ct_watch.destroy.notify = ct_watch_handle_destroy;
	wl_signal_add(&ct_new_surface->events.destroy, &ct_watch.destroy);
	return surface;
}

static void ct_set_target(struct wp_commit_timer_v1 *timer, int64_t target) {
	uint64_t sec = (uint64_t)(target / NSEC_PER_SEC);
	uint32_t nsec = (uint32_t)(target % NSEC_PER_SEC);
	wp_commit_timer_v1_set_timestamp(timer, (uint32_t)(sec >> 32),
		(uint32_t)sec, nsec);
}

static void ct_commit(struct wl_surface *surface, int32_t scale) {
	wl_surface_set_buffer_scale(surface, scale);
	wl_surface_commit(surface);
}

static void ct_pump_until_applied(struct ct *ct, size_t n) {
	int64_t deadline = get_current_time_nsec() + DEADLINE;
	while (ct_watch.n < n) {
		assert(get_current_time_nsec() < deadline);
		wl_display_flush(ct->conn);
		ct_dispatch_server(1);
		ct_pump(ct);
	}
}

// Pump until the given time has passed.
static void ct_pump_past(struct ct *ct, int64_t time) {
	while (get_current_time_nsec() <= time) {
		wl_display_flush(ct->conn);
		ct_dispatch_server(1);
		ct_pump(ct);
	}
}

static int count_open_fds(void) {
	int n = 0;
	for (int fd = 0; fd < 1024; fd++) {
		if (fcntl(fd, F_GETFD) != -1) {
			n++;
		}
	}
	return n;
}

static void test_timestamped_commit_stays_cached(void) {
	struct ct ct;
	ct_connect(&ct);
	struct wp_commit_timer_v1 *timer;
	struct wl_surface *surface = ct_create_timed_surface(&ct, &timer);

	int64_t target = get_current_time_nsec() + 30 * MSEC;
	ct_set_target(timer, target);
	ct_commit(surface, 2);
	ct_pump(&ct);
	assert(ct_watch.n == 0);

	ct_pump_until_applied(&ct, 1);
	assert(ct_watch.applies[0].scale == 2);
	assert(ct_watch.applies[0].time >= target);
	printf("protocol: a timestamped commit stays cached until its target\n");

	wp_commit_timer_v1_destroy(timer);
	wl_surface_destroy(surface);
	ct_disconnect(&ct);
}

static void test_short_target(void) {
	struct ct ct;
	ct_connect(&ct);
	struct wp_commit_timer_v1 *timer;
	struct wl_surface *surface = ct_create_timed_surface(&ct, &timer);

	int64_t target = get_current_time_nsec() + 50 * USEC;
	ct_set_target(timer, target);
	ct_commit(surface, 2);
	ct_pump_until_applied(&ct, 1);
	assert(ct_watch.applies[0].time >= target);

	// A target that has already passed can apply in the request dispatch.
	ct_set_target(timer, get_current_time_nsec() - MSEC);
	ct_commit(surface, 3);
	int first_dispatch = ct_dispatch_no + 1;
	ct_pump(&ct);
	assert(ct_watch.n == 2 && ct_watch.applies[1].scale == 3);
	assert(ct_watch.applies[1].dispatch_no == first_dispatch);

	wp_commit_timer_v1_destroy(timer);
	wl_surface_destroy(surface);
	ct_disconnect(&ct);
}

static void test_far_future_targets(void) {
	struct ct ct;
	ct_connect(&ct);
	struct wp_commit_timer_v1 *timer;
	struct wl_surface *surface = ct_create_timed_surface(&ct, &timer);

	ct_set_target(timer, INT64_MAX / 2);
	ct_commit(surface, 2);
	wp_commit_timer_v1_set_timestamp(timer, UINT32_MAX, UINT32_MAX, 999999999);
	ct_commit(surface, 3);
	ct_pump(&ct);
	assert(ct_watch.n == 0);
	assert(commit_timing_surface_head_release(ct_watch.surface) == INT64_MAX / 2);
	assert(commit_timing_surface_tail_release(ct_watch.surface) == INT64_MAX);

	wp_commit_timer_v1_destroy(timer);
	wl_surface_destroy(surface);
	ct_disconnect(&ct);
}

static void test_two_held_apply_separately_in_order(void) {
	struct ct ct;
	ct_connect(&ct);
	struct wp_commit_timer_v1 *timer;
	struct wl_surface *surface = ct_create_timed_surface(&ct, &timer);

	int64_t now = get_current_time_nsec();
	ct_set_target(timer, now + 20 * MSEC);
	ct_commit(surface, 1);
	ct_set_target(timer, now + 40 * MSEC);
	ct_commit(surface, 2);
	ct_pump(&ct);
	assert(ct_watch.n == 0);

	ct_pump_until_applied(&ct, 2);
	assert(ct_watch.n == 2);
	assert(ct_watch.applies[0].scale == 1 && ct_watch.applies[1].scale == 2);
	assert(ct_watch.applies[0].seq < ct_watch.applies[1].seq);
	assert(ct_watch.applies[0].time >= now + 20 * MSEC);
	assert(ct_watch.applies[1].time >= now + 40 * MSEC);
	printf("protocol: two held commits apply separately and in order\n");

	wp_commit_timer_v1_destroy(timer);
	wl_surface_destroy(surface);
	ct_disconnect(&ct);
}

static void test_untimestamped_applies_with_held(void) {
	struct ct ct;
	ct_connect(&ct);
	struct wp_commit_timer_v1 *timer;
	struct wl_surface *surface = ct_create_timed_surface(&ct, &timer);

	int64_t target = get_current_time_nsec() + 20 * MSEC;
	ct_set_target(timer, target);
	ct_commit(surface, 2);
	ct_commit(surface, 3);
	ct_pump(&ct);
	assert(ct_watch.n == 0);

	ct_pump_until_applied(&ct, 2);
	assert(ct_watch.n == 2);
	assert(ct_watch.applies[0].scale == 2 && ct_watch.applies[1].scale == 3);
	assert(ct_watch.applies[1].time >= target);
	// Both are applied by the dispatch that released the held one, so the
	// held one is never shown on its own.
	assert(ct_watch.applies[0].dispatch_no == ct_watch.applies[1].dispatch_no);
	printf("protocol: an untimestamped commit applies with the held one before it\n");

	wp_commit_timer_v1_destroy(timer);
	wl_surface_destroy(surface);
	ct_disconnect(&ct);
}

static void test_later_release_raised_to_predecessor(void) {
	struct ct ct;
	ct_connect(&ct);
	struct wp_commit_timer_v1 *timer;
	struct wl_surface *surface = ct_create_timed_surface(&ct, &timer);

	int64_t now = get_current_time_nsec();
	ct_set_target(timer, now + 40 * MSEC);
	ct_commit(surface, 2);
	ct_set_target(timer, now + 10 * MSEC);
	ct_commit(surface, 3);
	ct_pump(&ct);
	assert(ct_watch.n == 0);

	// Both are released by the same timerfd dispatch, so only the held list
	// shows the raise.
	int64_t first = commit_timing_surface_head_release(ct_watch.surface);
	assert(first == now + 40 * MSEC);
	assert(commit_timing_surface_tail_release(ct_watch.surface) == first);

	ct_pump_until_applied(&ct, 2);
	assert(ct_watch.applies[0].scale == 2 && ct_watch.applies[1].scale == 3);
	assert(ct_watch.applies[0].time >= now + 40 * MSEC);
	assert(ct_watch.applies[1].time >= now + 40 * MSEC);
	printf("protocol: an earlier release is raised to its predecessor's\n");

	wp_commit_timer_v1_destroy(timer);
	wl_surface_destroy(surface);
	ct_disconnect(&ct);
}

// The child is synchronized, so each of its commits is cached until the
// parent's next commit. Both parent commits are held at once, and each must
// apply only the child state committed before it.
static void test_synchronized_child_applies_with_its_parent(void) {
	struct ct ct;
	ct_connect(&ct);
	struct wp_commit_timer_v1 *timer;
	struct wl_surface *parent = ct_create_timed_surface(&ct, &timer);
	ct_new_surface = NULL;
	struct wl_surface *child = wl_compositor_create_surface(ct.compositor);
	struct wl_subsurface *subsurface =
		wl_subcompositor_get_subsurface(ct.subcompositor, child, parent);
	ct_pump(&ct);
	struct wlr_surface *wlr_child = ct_new_surface;
	assert(wlr_child != NULL);
	// The subsurface is added with the parent's next commit.
	wl_surface_commit(parent);
	ct_pump_until_applied(&ct, 1);

	int64_t now = get_current_time_nsec();
	ct_commit(child, 2);
	ct_set_target(timer, now + 20 * MSEC);
	ct_commit(parent, 1);
	ct_commit(child, 3);
	ct_set_target(timer, now + 200 * MSEC);
	ct_commit(parent, 2);
	ct_pump(&ct);
	assert(ct_watch.n == 1);
	assert(wlr_child->current.scale == 1);

	ct_pump_until_applied(&ct, 2);
	assert(ct_watch.applies[1].scale == 1);
	assert(ct_watch.applies[1].time < now + 200 * MSEC);
	assert(wlr_child->current.scale == 2);
	ct_pump_until_applied(&ct, 3);
	assert(ct_watch.applies[2].scale == 2);
	assert(wlr_child->current.scale == 3);
	printf("protocol: a synchronized child applies with its own held parent commit\n");

	wl_subsurface_destroy(subsurface);
	wl_surface_destroy(child);
	wp_commit_timer_v1_destroy(timer);
	wl_surface_destroy(parent);
	ct_disconnect(&ct);
}

static void test_timer_destroy_keeps_held(void) {
	struct ct ct;
	ct_connect(&ct);
	struct wp_commit_timer_v1 *timer;
	struct wl_surface *surface = ct_create_timed_surface(&ct, &timer);

	int64_t target = get_current_time_nsec() + 30 * MSEC;
	ct_set_target(timer, target);
	ct_commit(surface, 2);
	wp_commit_timer_v1_destroy(timer);
	ct_pump(&ct);
	assert(ct_watch.n == 0);

	ct_pump_until_applied(&ct, 1);
	assert(ct_watch.applies[0].scale == 2);
	assert(ct_watch.applies[0].time >= target);
	printf("protocol: destroying the timer keeps the held commit\n");

	wl_surface_destroy(surface);
	ct_disconnect(&ct);
}

static void test_surface_destroy_discards(void) {
	struct ct ct;
	ct_connect(&ct);
	int fds_before = count_open_fds();
	struct wp_commit_timer_v1 *timer;
	struct wl_surface *surface = ct_create_timed_surface(&ct, &timer);

	ct_set_target(timer, get_current_time_nsec() + 10 * NSEC_PER_SEC);
	ct_commit(surface, 2);
	ct_pump(&ct);
	assert(ct_watch.n == 0);

	wl_surface_destroy(surface);
	ct_pump(&ct);
	assert(ct_watch.surface == NULL && ct_watch.n == 0);
	assert(count_open_fds() == fds_before);
	printf("protocol: destroying the surface discards the held commit\n");

	ct_set_target(timer, get_current_time_nsec());
	ct_expect_error(&ct, &wp_commit_timer_v1_interface,
		WP_COMMIT_TIMER_V1_ERROR_SURFACE_DESTROYED);
	printf("protocol: set_timestamp after surface destruction is an error\n");

	wp_commit_timer_v1_destroy(timer);
	ct_disconnect(&ct);
}

static void test_errors(void) {
	struct ct ct;
	struct wp_commit_timer_v1 *timer;
	struct wl_surface *surface;

	ct_connect(&ct);
	surface = ct_create_timed_surface(&ct, &timer);
	struct wp_commit_timer_v1 *second =
		wp_commit_timing_manager_v1_get_timer(ct.manager, surface);
	ct_expect_error(&ct, &wp_commit_timing_manager_v1_interface,
		WP_COMMIT_TIMING_MANAGER_V1_ERROR_COMMIT_TIMER_EXISTS);
	wp_commit_timer_v1_destroy(second);
	wp_commit_timer_v1_destroy(timer);
	wl_surface_destroy(surface);
	ct_disconnect(&ct);
	printf("protocol: a second timer for a surface is an error\n");

	ct_connect(&ct);
	surface = ct_create_timed_surface(&ct, &timer);
	int64_t target = get_current_time_nsec() + 10 * MSEC;
	ct_set_target(timer, target);
	ct_set_target(timer, target);
	ct_expect_error(&ct, &wp_commit_timer_v1_interface,
		WP_COMMIT_TIMER_V1_ERROR_TIMESTAMP_EXISTS);
	wp_commit_timer_v1_destroy(timer);
	wl_surface_destroy(surface);
	ct_disconnect(&ct);
	printf("protocol: two timestamps for one commit are an error\n");

	ct_connect(&ct);
	surface = ct_create_timed_surface(&ct, &timer);
	wp_commit_timer_v1_set_timestamp(timer, 0, 1, 1000000000);
	ct_expect_error(&ct, &wp_commit_timer_v1_interface,
		WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP);
	wp_commit_timer_v1_destroy(timer);
	wl_surface_destroy(surface);
	ct_disconnect(&ct);
	printf("protocol: tv_nsec of one second is an error\n");
}

// Stands in for the implicit-fence path, as tx_handle_hook_client_commit()
// does in test_commit_deferral.c: when armed, the surface's next commit is
// deferred on a pipe the test controls.
static struct {
	struct wl_listener client_commit;
	struct wlr_surface *surface;
	int fence_fd;
} ct_defer;

static void ct_defer_handle_client_commit(struct wl_listener *listener,
		void *data) {
	if (ct_defer.fence_fd < 0) {
		return;
	}
	int fds[1] = { ct_defer.fence_fd };
	ct_defer.fence_fd = -1;
	commit_deferral_defer_pending_on_fences(ct_defer.surface, ct_loop, fds, 1, 0);
}

static void test_deferral_and_timing(bool fence_first) {
	struct ct ct;
	ct_connect(&ct);
	struct wp_commit_timer_v1 *timer;
	struct wl_surface *surface = ct_create_timed_surface(&ct, &timer);

	int fence[2];
	assert(pipe(fence) == 0);
	ct_defer.surface = ct_watch.surface;
	ct_defer.fence_fd = fence[0];
	ct_defer.client_commit.notify = ct_defer_handle_client_commit;
	wl_signal_add(&ct_watch.surface->events.client_commit, &ct_defer.client_commit);

	int64_t target = get_current_time_nsec() + 20 * MSEC;
	ct_set_target(timer, target);
	ct_commit(surface, 2);
	ct_pump(&ct);
	assert(ct_defer.fence_fd < 0);
	assert(ct_watch.n == 0);

	if (!fence_first) {
		ct_pump_past(&ct, target + 5 * MSEC);
		assert(ct_watch.n == 0);
	}
	int64_t written = get_current_time_nsec();
	assert(write(fence[1], "x", 1) == 1);

	ct_pump_until_applied(&ct, 1);
	assert(ct_watch.applies[0].scale == 2);
	assert(ct_watch.applies[0].time >= written);
	assert(ct_watch.applies[0].time >= target);
	printf("protocol: deferral and timing hold both release (%s)\n",
		fence_first ? "fence first" : "target first");

	close(fence[1]);
	wl_list_remove(&ct_defer.client_commit.link);
	wp_commit_timer_v1_destroy(timer);
	wl_surface_destroy(surface);
	ct_disconnect(&ct);
}

static void test_deferral_and_timing_both_release(void) {
	test_deferral_and_timing(false);
	test_deferral_and_timing(true);
}

// --- per-output timing ---------------------------------------------------------
//
// Simulate presentation feedback so fixed and adaptive refresh exercise
// the same protocol lower bound independently of host scheduling.
static struct wlr_output *ct_output_create(void) {
	struct wlr_output *output = wlr_headless_add_output(ct_backend, 1920, 1080);
	assert(output != NULL);
	struct wlr_output_state ostate;
	wlr_output_state_init(&ostate);
	wlr_output_state_set_enabled(&ostate, true);
	wlr_output_state_set_custom_mode(&ostate, 1920, 1080, 240000);
	assert(wlr_output_commit_state(output, &ostate));
	wlr_output_state_finish(&ostate);
	// Flush the present event the headless backend defers for this commit.
	wl_event_loop_dispatch(ct_loop, 0);
	return output;
}

// Hold a commit with a target 30 ms away and return its release time,
// leaving it held.
static int64_t ct_hold_release(struct ct *ct, struct wp_commit_timer_v1 *timer,
		struct wl_surface *surface, int64_t *target) {
	*target = get_current_time_nsec() + 30 * MSEC;
	ct_set_target(timer, *target);
	ct_commit(surface, 2);
	size_t n = ct_watch.n;
	ct_pump(ct);
	assert(ct_watch.n == n);
	int64_t release = commit_timing_surface_head_release(ct_watch.surface);
	assert(release > 0);
	return release;
}

static void test_output_release_at_target(bool adaptive_sync) {
	struct ct ct;
	ct_connect(&ct);
	struct wp_commit_timer_v1 *timer;
	struct wl_surface *surface = ct_create_timed_surface(&ct, &timer);
	struct wlr_output *output = ct_output_create();
	wlr_commit_timer_v1_set_output(ct_new_timer, output);
	output->adaptive_sync_status = adaptive_sync ?
		WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED : WLR_OUTPUT_ADAPTIVE_SYNC_DISABLED;

	ct_set_target(timer, get_current_time_nsec() - MSEC);
	ct_commit(surface, 1);
	ct_pump_until_applied(&ct, 1);
	// Seed a fixed output grid or a previous adaptive presentation with a
	// 3 ms delay. Neither guarantees a minimum delay on the next frame.
	struct wlr_output_event_present event = {
		.commit_seq = ++output->commit_seq,
		.presented = true,
		.refresh = 4 * MSEC,
	};
	timespec_from_nsec(&event.when, ct_watch.applies[0].time + 3 * MSEC);
	wlr_output_send_present(output, &event);

	int64_t target;
	assert(ct_hold_release(&ct, timer, surface, &target) == target);
	ct_pump_until_applied(&ct, 2);
	assert(ct_watch.applies[1].time >= target);

	wp_commit_timer_v1_destroy(timer);
	wl_surface_destroy(surface);
	ct_disconnect(&ct);
	wlr_output_destroy(output);
}

static void test_output_destroyed_while_held(void) {
	struct ct ct;
	ct_connect(&ct);
	struct wp_commit_timer_v1 *timer;
	struct wl_surface *surface = ct_create_timed_surface(&ct, &timer);
	struct wlr_output *output = ct_output_create();
	wlr_commit_timer_v1_set_output(ct_new_timer, output);

	int64_t target;
	int64_t release = ct_hold_release(&ct, timer, surface, &target);
	wlr_output_destroy(output);
	assert(commit_timing_surface_output(ct_watch.surface) == NULL);
	assert(commit_timing_surface_head_release(ct_watch.surface) == release);
	ct_pump_until_applied(&ct, 1);
	assert(ct_watch.applies[0].time >= target);

	assert(ct_hold_release(&ct, timer, surface, &target) == target);
	ct_pump_until_applied(&ct, 2);
	assert(ct_watch.applies[1].time >= target);
	printf("protocol: destroying the output keeps held commits\n");

	wp_commit_timer_v1_destroy(timer);
	wl_surface_destroy(surface);
	ct_disconnect(&ct);
}

// Create a surface and a timer on it, with the surface shown in the scene
// either before or after the timer exists.
static struct wl_surface *ct_create_scene_surface(struct ct *ct,
		struct wlr_scene *scene, bool scene_first,
		struct wp_commit_timer_v1 **timer, struct wlr_surface **wlr_surface) {
	ct_new_surface = NULL;
	ct_new_timer = NULL;
	struct wl_surface *surface = wl_compositor_create_surface(ct->compositor);
	if (!scene_first) {
		*timer = wp_commit_timing_manager_v1_get_timer(ct->manager, surface);
	}
	ct_pump(ct);
	assert(ct_new_surface != NULL);
	*wlr_surface = ct_new_surface;

	// A scene buffer without a client buffer has no size, so it enters no
	// output until it is given one.
	struct wlr_scene_surface *scene_surface =
		wlr_scene_surface_create(&scene->tree, *wlr_surface);
	assert(scene_surface != NULL);
	wlr_scene_buffer_set_dest_size(scene_surface->buffer, 100, 100);

	if (scene_first) {
		*timer = wp_commit_timing_manager_v1_get_timer(ct->manager, surface);
		ct_pump(ct);
	}
	assert(ct_new_timer != NULL);
	return surface;
}

static void test_scene_two_timers(void) {
	struct ct ct;
	ct_connect(&ct);
	struct wlr_output *output = ct_output_create();
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene != NULL);
	struct wlr_scene_output *scene_output = wlr_scene_output_create(scene, output);
	assert(scene_output != NULL);
	wlr_scene_set_commit_timing_manager_v1(scene, ct_manager);

	struct wp_commit_timer_v1 *timer1, *timer2, *timer3, *timer4;
	struct wlr_surface *wlr_surface1, *wlr_surface2, *wlr_surface3, *wlr_surface4;
	struct wl_surface *surface1 = ct_create_scene_surface(&ct, scene, false,
		&timer1, &wlr_surface1);
	struct wl_surface *surface2 = ct_create_scene_surface(&ct, scene, false,
		&timer2, &wlr_surface2);
	assert(commit_timing_surface_output(wlr_surface1) == output);
	assert(commit_timing_surface_output(wlr_surface2) == output);
	printf("scene: timers on shown surfaces get the primary output\n");

	// Two timers are tracked, so destroying them exercises the scene's
	// per-timer destroy listeners one after the other.
	wp_commit_timer_v1_destroy(timer1);
	ct_pump(&ct);
	wp_commit_timer_v1_destroy(timer2);
	ct_pump(&ct);

	struct wl_surface *surface3 = ct_create_scene_surface(&ct, scene, false,
		&timer3, &wlr_surface3);
	assert(commit_timing_surface_output(wlr_surface3) == output);
	struct wl_surface *surface4 = ct_create_scene_surface(&ct, scene, true,
		&timer4, &wlr_surface4);
	assert(commit_timing_surface_output(wlr_surface4) == output);
	printf("scene: timers created after two were destroyed get the primary output\n");

	wp_commit_timer_v1_destroy(timer3);
	wp_commit_timer_v1_destroy(timer4);
	wl_surface_destroy(surface1);
	wl_surface_destroy(surface2);
	wl_surface_destroy(surface3);
	wl_surface_destroy(surface4);
	ct_pump(&ct);
	ct_disconnect(&ct);
	wlr_scene_node_destroy(&scene->tree.node);
	wlr_output_destroy(output);
}

static void test_protocol(void) {
	assert(commit_fence_deferral_enabled());

	ct_server = wl_display_create();
	assert(ct_server != NULL);
	ct_loop = wl_display_get_event_loop(ct_server);
	struct wlr_compositor *compositor = wlr_compositor_create(ct_server, 6, NULL);
	assert(compositor != NULL);
	assert(wlr_subcompositor_create(ct_server) != NULL);
	ct_manager = wlr_commit_timing_manager_v1_create(ct_server, 1);
	assert(ct_manager != NULL);
	wl_signal_add(&compositor->events.new_surface, &ct_new_surface_listener);
	wl_signal_add(&ct_manager->events.new_timer, &ct_new_timer_listener);
	ct_backend = wlr_headless_backend_create(ct_loop);
	assert(ct_backend != NULL);

	test_timestamped_commit_stays_cached();
	test_short_target();
	test_far_future_targets();
	test_two_held_apply_separately_in_order();
	test_untimestamped_applies_with_held();
	test_later_release_raised_to_predecessor();
	test_synchronized_child_applies_with_its_parent();
	test_timer_destroy_keeps_held();
	test_surface_destroy_discards();
	test_errors();
	test_deferral_and_timing_both_release();
	test_output_release_at_target(false);
	test_output_release_at_target(true);
	test_output_destroyed_while_held();
	test_scene_two_timers();

	wlr_backend_destroy(ct_backend);
	wl_list_remove(&ct_new_timer_listener.link);
	wl_list_remove(&ct_new_surface_listener.link);
	wl_display_destroy_clients(ct_server);
	wl_display_destroy(ct_server);
}

int main(void) {
#ifdef NDEBUG
	fputs("NDEBUG must be disabled for tests\n", stderr);
	return 1;
#endif
	wlr_log_init(WLR_ERROR, NULL);
	// The deferral test writes to a fence pipe whose read end the deferral
	// may already have closed.
	signal(SIGPIPE, SIG_IGN);
	test_hold();
	test_protocol();
	return 0;
}
