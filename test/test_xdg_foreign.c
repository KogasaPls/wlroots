#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_xdg_foreign_registry.h>
#include <wlr/types/wlr_xdg_foreign_v1.h>
#include <wlr/types/wlr_xdg_foreign_v2.h>
#include "xdg-foreign-unstable-v1-client-protocol.h"
#include "xdg-foreign-unstable-v2-client-protocol.h"

struct fixture {
	struct wl_display *server, *conn;
	struct wl_event_loop *loop;
	struct wlr_xdg_foreign_registry *registry;
	struct wl_compositor *compositor;
	struct zxdg_exporter_v1 *exporter_v1;
	struct zxdg_importer_v1 *importer_v1;
	struct zxdg_exporter_v2 *exporter_v2;
	struct zxdg_importer_v2 *importer_v2;
};

static void handle_global(void *data, struct wl_registry *registry, uint32_t name,
		const char *interface, uint32_t version) {
	struct fixture *ctx = data;
	if (strcmp(interface, wl_compositor_interface.name) == 0) {
		ctx->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 1);
	} else if (strcmp(interface, zxdg_exporter_v1_interface.name) == 0) {
		ctx->exporter_v1 = wl_registry_bind(registry, name, &zxdg_exporter_v1_interface, 1);
	} else if (strcmp(interface, zxdg_importer_v1_interface.name) == 0) {
		ctx->importer_v1 = wl_registry_bind(registry, name, &zxdg_importer_v1_interface, 1);
	} else if (strcmp(interface, zxdg_exporter_v2_interface.name) == 0) {
		ctx->exporter_v2 = wl_registry_bind(registry, name, &zxdg_exporter_v2_interface, 1);
	} else if (strcmp(interface, zxdg_importer_v2_interface.name) == 0) {
		ctx->importer_v2 = wl_registry_bind(registry, name, &zxdg_importer_v2_interface, 1);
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

// A protocol error fails the dispatch, so every round trip also checks that
// the client is still connected.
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

struct handle {
	char value[64];
};

static void record_handle(struct handle *handle, const char *value) {
	assert(handle->value[0] == '\0');
	assert(strlen(value) > 0 && strlen(value) < sizeof(handle->value));
	strcpy(handle->value, value);
}

static void handle_exported_v1(void *data, struct zxdg_exported_v1 *exported,
		const char *handle) {
	record_handle(data, handle);
}

static const struct zxdg_exported_v1_listener exported_v1_listener = {
	.handle = handle_exported_v1,
};

static void handle_imported_v1_destroyed(void *data, struct zxdg_imported_v1 *imported) {
	*(bool *)data = true;
}

static const struct zxdg_imported_v1_listener imported_v1_listener = {
	.destroyed = handle_imported_v1_destroyed,
};

static void handle_exported_v2(void *data, struct zxdg_exported_v2 *exported,
		const char *handle) {
	record_handle(data, handle);
}

static const struct zxdg_exported_v2_listener exported_v2_listener = {
	.handle = handle_exported_v2,
};

static void handle_imported_v2_destroyed(void *data, struct zxdg_imported_v2 *imported) {
	*(bool *)data = true;
}

static const struct zxdg_imported_v2_listener imported_v2_listener = {
	.destroyed = handle_imported_v2_destroyed,
};

// A surface that is not an xdg_toplevel, such as a layer surface, gets a
// handle that names nothing. The exporting client stays connected, and an
// importer is told at once that the handle is dead.
static void test_export_without_toplevel_v2(struct fixture *ctx) {
	struct wl_surface *surface = wl_compositor_create_surface(ctx->compositor);
	struct handle handle = {0};
	struct zxdg_exported_v2 *exported =
		zxdg_exporter_v2_export_toplevel(ctx->exporter_v2, surface);
	zxdg_exported_v2_add_listener(exported, &exported_v2_listener, &handle);
	dispatch(ctx);
	assert(handle.value[0] != '\0');
	assert(wl_list_empty(&ctx->registry->exported_surfaces));

	bool destroyed = false;
	struct zxdg_imported_v2 *imported =
		zxdg_importer_v2_import_toplevel(ctx->importer_v2, handle.value);
	zxdg_imported_v2_add_listener(imported, &imported_v2_listener, &destroyed);
	dispatch(ctx);
	assert(destroyed);

	zxdg_imported_v2_destroy(imported);
	zxdg_exported_v2_destroy(exported);
	wl_surface_destroy(surface);
	dispatch(ctx);
}

static void test_export_without_toplevel_v1(struct fixture *ctx) {
	struct wl_surface *surface = wl_compositor_create_surface(ctx->compositor);
	struct handle handle = {0};
	struct zxdg_exported_v1 *exported = zxdg_exporter_v1_export(ctx->exporter_v1, surface);
	zxdg_exported_v1_add_listener(exported, &exported_v1_listener, &handle);
	dispatch(ctx);
	assert(handle.value[0] != '\0');
	assert(wl_list_empty(&ctx->registry->exported_surfaces));

	bool destroyed = false;
	struct zxdg_imported_v1 *imported =
		zxdg_importer_v1_import(ctx->importer_v1, handle.value);
	zxdg_imported_v1_add_listener(imported, &imported_v1_listener, &destroyed);
	dispatch(ctx);
	assert(destroyed);

	zxdg_imported_v1_destroy(imported);
	zxdg_exported_v1_destroy(exported);
	wl_surface_destroy(surface);
	dispatch(ctx);
}

int main(void) {
#ifdef NDEBUG
	fputs("NDEBUG must be disabled for tests\n", stderr);
	return 1;
#endif
	struct fixture ctx = { .server = wl_display_create() };
	assert(ctx.server);
	ctx.loop = wl_display_get_event_loop(ctx.server);
	assert(wlr_compositor_create(ctx.server, 1, NULL));
	ctx.registry = wlr_xdg_foreign_registry_create(ctx.server);
	assert(ctx.registry);
	assert(wlr_xdg_foreign_v1_create(ctx.server, ctx.registry));
	assert(wlr_xdg_foreign_v2_create(ctx.server, ctx.registry));

	int pair[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
	assert(wl_client_create(ctx.server, pair[0]));
	ctx.conn = wl_display_connect_to_fd(pair[1]);
	assert(ctx.conn);
	struct wl_registry *registry = wl_display_get_registry(ctx.conn);
	wl_registry_add_listener(registry, &registry_listener, &ctx);
	dispatch(&ctx);
	assert(ctx.compositor && ctx.exporter_v1 && ctx.importer_v1 &&
		ctx.exporter_v2 && ctx.importer_v2);

	test_export_without_toplevel_v2(&ctx);
	test_export_without_toplevel_v1(&ctx);

	wl_display_disconnect(ctx.conn);
	wl_display_destroy_clients(ctx.server);
	wl_display_destroy(ctx.server);
	return 0;
}
