#include <assert.h>
#include <stdbool.h>
#include <string.h>
#include <sys/socket.h>
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include "util/global.h"

static int n_destroyed;
static int n_bound;
static uint32_t announced_name;

void __real_wl_global_destroy(struct wl_global *global);
void __wrap_wl_global_destroy(struct wl_global *global);
int __real_wl_event_source_timer_update(struct wl_event_source *source, int ms);
int __wrap_wl_event_source_timer_update(struct wl_event_source *source, int ms);

void __wrap_wl_global_destroy(struct wl_global *global) {
	n_destroyed++;
	__real_wl_global_destroy(global);
}

// A client can take arbitrarily long to process a removal: expire timers at once
int __wrap_wl_event_source_timer_update(struct wl_event_source *source, int ms) {
	return __real_wl_event_source_timer_update(source, ms > 0 ? 1 : 0);
}

static void bind_removed(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	assert(data == NULL);
	n_bound++;
	assert(wl_resource_create(client, &wl_output_interface, version, id) != NULL);
}

static void registry_global(void *data, struct wl_registry *registry,
		uint32_t name, const char *interface, uint32_t version) {
	if (strcmp(interface, wl_output_interface.name) == 0) {
		announced_name = name;
	}
}

static void registry_global_remove(void *data, struct wl_registry *registry,
		uint32_t name) {
	// No-op
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

static void dispatch_server(struct wl_display *display) {
	for (int i = 0; i < 3; i++) {
		wl_event_loop_dispatch(wl_display_get_event_loop(display), 10);
		wl_display_flush_clients(display);
	}
}

static struct wl_global *create_global(struct wl_display *display, int *data) {
	struct wl_global *global =
		wl_global_create(display, &wl_output_interface, 4, data, bind_removed);
	assert(global != NULL);
	return global;
}

static void test_unseen_global(struct wl_display *display) {
	int data = 0;
	n_destroyed = 0;
	wlr_global_destroy_safe(create_global(display, &data));
	assert(n_destroyed == 1);
}

static void test_late_bind(struct wl_display *display) {
	int data = 0;
	n_destroyed = n_bound = 0;
	struct wl_global *global = create_global(display, &data);

	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) == 0);
	assert(wl_client_create(display, fds[0]) != NULL);
	struct wl_display *client = wl_display_connect_to_fd(fds[1]);
	assert(client != NULL);

	struct wl_registry *registry = wl_display_get_registry(client);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_flush(client);
	dispatch_server(display);
	assert(wl_display_dispatch(client) >= 0);
	assert(announced_name != 0);

	wlr_global_destroy_safe(global);
	dispatch_server(display);
	assert(n_destroyed == 0);

	struct wl_output *output =
		wl_registry_bind(registry, announced_name, &wl_output_interface, 4);
	assert(output != NULL);
	wl_display_flush(client);
	dispatch_server(display);
	assert(n_bound == 1);
	assert(wl_display_dispatch(client) >= 0);
	assert(wl_display_get_error(client) == 0);

	wl_output_destroy(output);
	wl_registry_destroy(registry);
	wl_display_disconnect(client);
	dispatch_server(display);
	assert(n_destroyed == 1);
}

int main(void) {
#ifdef NDEBUG
	#error NDEBUG must be disabled for tests
#endif

	struct wl_display *display = wl_display_create();
	assert(display != NULL);

	test_late_bind(display);
	test_unseen_global(display);

	wl_display_destroy_clients(display);
	wl_display_destroy(display);
	return 0;
}
