// Headless commit scheduling and resource accounting tests. Pipe descriptors
// stand in for pollable sync files. Transaction tests use a Wayland socketpair.
#include <assert.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pixman.h>
#include <poll.h>
#include <stdio.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <inttypes.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-client-protocol.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/render/dmabuf.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_color_management_v1.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/types/wlr_color_representation_v1.h>
#include "color-management-v1-client-protocol.h"
#include "color-representation-v1-client-protocol.h"
#include "ext-session-lock-v1-client-protocol.h"
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_xdg_shell.h>
#include "presentation-time-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include <wlr/types/wlr_shm.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/util/addon.h>
#include <wlr/util/log.h>
#include "types/wlr_commit_deferral.h"
#include "types/wlr_subcompositor.h"
#include "util/env.h"

// --- deterministic allocation failure ---------------------------------------
//
// Wrap calls originating in this executable and the wlroots archive. All
// successful allocations use the real allocator, including under sanitizers.
static int calloc_fail_countdown;

void *__real_calloc(size_t nmemb, size_t size);
void *__wrap_calloc(size_t nmemb, size_t size);
void *__wrap_calloc(size_t nmemb, size_t size) {
	if (calloc_fail_countdown > 0 && --calloc_fail_countdown == 0) {
		return NULL;
	}
	return __real_calloc(nmemb, size);
}

// The parent has one synced object. Only the two-buffer discard needs a
// two-pointer allocation during this dispatch.
static bool fail_discard_reservation;

void *__real_wl_array_add(struct wl_array *array, size_t size);
void *__wrap_wl_array_add(struct wl_array *array, size_t size);
void *__wrap_wl_array_add(struct wl_array *array, size_t size) {
	if (fail_discard_reservation && size == 2 * sizeof(struct wlr_buffer *)) {
		fail_discard_reservation = false;
		return NULL;
	}
	return __real_wl_array_add(array, size);
}

// --- a deferral owner the test drives directly ------------------------------
//
// `ready` stands in for "all this commit's fences have signalled". Used for the
// bookkeeping tests (ordering, budgets); the fence tests further down use the
// real implicit-sync owner against real descriptors.
struct fake_deferral {
	struct commit_deferral deferral;
	struct wlr_surface *surface;
	uint32_t cached_seq;
	char tag;
	bool ready;
	bool applied;
	bool coalesced;
	int apply_order;
};

static int order_counter;
static int compositor_frame_order;
static int applied_total;
static int coalesced_total;
static char coalesce_log[64];

static void fake_finish(struct fake_deferral *fake) {
	commit_deferral_finish(&fake->deferral, fake->surface, fake->cached_seq);
}

static void fake_apply_if_ready(struct commit_deferral *deferral) {
	struct fake_deferral *fake = wl_container_of(deferral, fake, deferral);
	if (!fake->ready) {
		return;
	}
	fake->applied = true;
	fake->apply_order = ++order_counter;
	applied_total++;
	fake_finish(fake);
}

static void fake_coalesce(struct commit_deferral *deferral) {
	struct fake_deferral *fake = wl_container_of(deferral, fake, deferral);
	// The real owners strip the buffer here, which is what makes applying the
	// remainder safe. The point being asserted is only that coalescing is
	// distinct from applying a still-unready commit.
	assert(!fake->ready);
	fake->coalesced = true;
	coalesced_total++;
	size_t len = strlen(coalesce_log);
	if (len + 1 < sizeof(coalesce_log)) {
		coalesce_log[len] = fake->tag;
		coalesce_log[len + 1] = '\0';
	}
	fake_finish(fake);
}

static const struct commit_deferral_cost no_cost = {0};

// Takes a real cached-state lock, the way the production owners do, so that
// finishing releases one rather than asserting.
static void fake_start(struct fake_deferral *fake, struct wlr_surface *surface,
		struct commit_deferral_cost cost) {
	fake->surface = surface;
	commit_deferral_init(&fake->deferral);
	fake->cached_seq = wlr_surface_lock_pending(surface);
	commit_deferral_start(&fake->deferral, surface, fake->cached_seq, cost,
		fake_apply_if_ready, fake_coalesce);
	// The real pipeline enforces the budgets a step later, from
	// commit_deferral_enforce_cached_counts(), because coalescing applies
	// commits and commit_deferral_start() is reached from a point that cannot
	// survive that. Model the same order here.
	commit_deferral_enforce_cached_counts(surface, fake->deferral.client);
}

static void on_compositor_frame(struct wl_listener *l, void *data) {
	compositor_frame_order = ++order_counter;
}

static int64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void reset(void) {
	order_counter = 0;
	compositor_frame_order = 0;
	applied_total = 0;
	coalesced_total = 0;
	coalesce_log[0] = '\0';
}

static void pump(struct wl_event_loop *loop, int ms) {
	int64_t t0 = now_ms();
	do {
		wl_event_loop_dispatch(loop, 1);
	} while (now_ms() - t0 < ms);
}

static bool fd_is_open(int fd) {
	return fcntl(fd, F_GETFD) != -1 || errno != EBADF;
}

// An anonymous regular file. Two things below need one: a descriptor an epoll
// set refuses to take (epoll_ctl answers EPERM for regular files), and a
// descriptor DMA_BUF_IOCTL_EXPORT_SYNC_FILE genuinely fails on. mkstemp() is
// POSIX; memfd_create() would do the same job but is a GNU extension, and
// wlroots' rule is C11 and POSIX without GNU-isms.
static int anon_file_fd(void) {
	const char *dir = getenv("TMPDIR");
	if (dir == NULL || dir[0] == '\0') {
		dir = "/tmp";
	}
	char path[PATH_MAX];
	int n = snprintf(path, sizeof(path), "%s/wlr-commit-deferral-XXXXXX", dir);
	assert(n > 0 && (size_t)n < sizeof(path));
	int fd = mkstemp(path);
	assert(fd >= 0);
	assert(unlink(path) == 0);
	return fd;
}

// --- buffers ----------------------------------------------------------------

static int fake_buffer_destroyed;

static void fake_buffer_destroy(struct wlr_buffer *buffer) {
	fake_buffer_destroyed++;
}

static const struct wlr_buffer_impl fake_buffer_impl = {
	.destroy = fake_buffer_destroy,
};

// A buffer that claims to be a DMA-BUF over a descriptor which is not one, so
// that DMA_BUF_IOCTL_EXPORT_SYNC_FILE genuinely fails on it.
struct fake_dmabuf {
	struct wlr_buffer base;
	int fd;
};

static void fake_dmabuf_destroy(struct wlr_buffer *buffer) {
	fake_buffer_destroyed++;
}

static bool fake_dmabuf_get_dmabuf(struct wlr_buffer *buffer,
		struct wlr_dmabuf_attributes *attribs) {
	struct fake_dmabuf *fake = wl_container_of(buffer, fake, base);
	*attribs = (struct wlr_dmabuf_attributes){
		.width = buffer->width,
		.height = buffer->height,
		.format = 0x34325258, // DRM_FORMAT_XRGB8888
		.n_planes = 1,
		.offset[0] = 0,
		.stride[0] = buffer->width * 4,
		.fd[0] = fake->fd,
	};
	return true;
}

static const struct wlr_buffer_impl fake_dmabuf_impl = {
	.destroy = fake_dmabuf_destroy,
	.get_dmabuf = fake_dmabuf_get_dmabuf,
};

// --- a surface built by hand ------------------------------------------------
//
// Enough of one to run the real commit path: locking and unlocking cached
// state, committing it, and stripping a buffer back out of it.

static struct wlr_compositor fake_compositor; // renderer == NULL

static void fake_state_init(struct wlr_surface_state *state) {
	*state = (struct wlr_surface_state){
		.scale = 1,
		.transform = WL_OUTPUT_TRANSFORM_NORMAL,
	};
	wl_list_init(&state->subsurfaces_above);
	wl_list_init(&state->subsurfaces_below);
	wl_list_init(&state->frame_callback_list);
	pixman_region32_init(&state->surface_damage);
	pixman_region32_init(&state->buffer_damage);
	pixman_region32_init(&state->opaque);
	pixman_region32_init(&state->input);
	wl_array_init(&state->synced);
}

static void fake_state_finish(struct wlr_surface_state *state) {
	pixman_region32_fini(&state->surface_damage);
	pixman_region32_fini(&state->buffer_damage);
	pixman_region32_fini(&state->opaque);
	pixman_region32_fini(&state->input);
	wl_array_release(&state->synced);
}

static void fake_surface_init(struct wlr_surface *surface,
		struct wl_client *client) {
	*surface = (struct wlr_surface){0};
	surface->compositor = &fake_compositor;
	fake_state_init(&surface->current);
	fake_state_init(&surface->pending);
	surface->pending.seq = 1;
	wl_list_init(&surface->cached);
	wl_list_init(&surface->current_outputs);
	wl_list_init(&surface->synced);
	wlr_addon_set_init(&surface->addons);
	wl_signal_init(&surface->events.client_commit);
	wl_signal_init(&surface->events.commit);
	wl_signal_init(&surface->events.map);
	wl_signal_init(&surface->events.unmap);
	wl_signal_init(&surface->events.new_subsurface);
	wl_signal_init(&surface->events.destroy);
	pixman_region32_init(&surface->buffer_damage);
	pixman_region32_init(&surface->opaque_region);
	pixman_region32_init(&surface->input_region);
	if (client != NULL) {
		// Only ever used to answer wl_resource_get_client().
		surface->resource = wl_resource_create(client, &wl_surface_interface,
			6, 0);
		assert(surface->resource != NULL);
	}
}

static void fake_surface_finish(struct wlr_surface *surface) {
	assert(wl_list_empty(&surface->cached));
	fake_state_finish(&surface->current);
	fake_state_finish(&surface->pending);
	wlr_addon_set_finish(&surface->addons);
	pixman_region32_fini(&surface->buffer_damage);
	pixman_region32_fini(&surface->opaque_region);
	pixman_region32_fini(&surface->input_region);
}

// A cached state as surface_cache_pending() would leave it: heap allocated,
// because applying it frees it.
static struct wlr_surface_state *fake_cache(struct wlr_surface *surface,
		uint32_t seq, int32_t scale, size_t locks) {
	struct surface_cache_entry *entry = calloc(1, sizeof(*entry));
	assert(entry != NULL);
	struct wlr_surface_state *state = &entry->state;
	fake_state_init(state);
	entry->surface = surface;
	wl_list_init(&entry->ready_link);
	wl_list_init(&entry->children);
	wl_list_init(&entry->parent_link);
	wl_list_init(&entry->charge_link);
	wl_list_init(&entry->blocker_link);
	state->seq = seq;
	state->scale = scale;
	state->committed = WLR_SURFACE_STATE_SCALE;
	state->cached_state_locks = locks;
	wl_list_insert(surface->cached.prev, &state->cached_state_link);
	return state;
}

// Attach a buffer to the pending state the way a commit would.
static void fake_attach_pending(struct wlr_surface *surface,
		struct wlr_buffer *buffer, int width, int height) {
	surface->pending.buffer = wlr_buffer_lock(buffer);
	surface->pending.buffer_width = width;
	surface->pending.buffer_height = height;
	surface->pending.width = width;
	surface->pending.height = height;
	surface->pending.committed |= WLR_SURFACE_STATE_BUFFER |
		WLR_SURFACE_STATE_SURFACE_DAMAGE | WLR_SURFACE_STATE_BUFFER_DAMAGE;
	pixman_region32_union_rect(&surface->pending.surface_damage,
		&surface->pending.surface_damage, 0, 0, width, height);
	pixman_region32_union_rect(&surface->pending.buffer_damage,
		&surface->pending.buffer_damage, 0, 0, width, height);
}

static bool pending_has_buffer(struct wlr_surface *surface) {
	return surface->pending.buffer != NULL ||
		(surface->pending.committed & WLR_SURFACE_STATE_BUFFER) != 0;
}

// Count distinct parent updates still awaited by these queued commits.
static size_t pending_transactions(struct wlr_subsurface *sub) {
	if (!commit_fence_deferral_enabled()) {
		return sub->has_cache;
	}
	size_t count = 0;
	uint32_t parent_seq = 0;
	struct wlr_surface_state *state;
	wl_list_for_each(state, &sub->surface->cached, cached_state_link) {
		struct surface_cache_entry *entry = surface_cache_entry(state);
		if (entry->synchronized) {
			uint32_t seq = entry->claimed ? entry->parent_seq : sub->parent->pending.seq;
			if (!count || seq != parent_seq) {
				count++;
				parent_seq = seq;
			}
		}
	}
	return count;
}

// --- a real client, for the transaction test (§19) ---------------------------
//
// Everything above builds its surfaces by hand, which is enough for the
// bookkeeping but cannot produce a wlr_subsurface: every path that creates one
// starts at a wl_subcompositor.get_subsurface request. So §19 runs both ends of
// a connection in this process — libwayland-server on one end of a socketpair,
// libwayland-client on the other — and drives real requests. Neither side may
// block on the other, hence tx_pump().

struct tx {
	// Server side.
	struct wl_display *server;
	struct wl_event_loop *loop;
	struct wl_client *client;
	struct wl_listener new_surface;
	// Every surface the protocol sections create, in creation order. Sections
	// take the indices they need off n_surfaces before creating theirs.
	struct wlr_surface *surfaces[256];
	size_t n_surfaces;

	// Client side. `conn` is a libwayland-*client* wl_display; the two types
	// share a tag but nothing else, so it never goes near a server function.
	struct wl_display *conn;
	struct wl_compositor *compositor;
	struct wl_subcompositor *subcompositor;
	uint32_t presentation_name, viewporter_name, color_repr_name, color_manager_name, shm_name;
	uint32_t xdg_shell_name;
	uint32_t lock_manager_name, output_name;
	uint32_t layer_shell_name;
};

static void tx_handle_new_surface(struct wl_listener *listener, void *data) {
	struct tx *tx = wl_container_of(listener, tx, new_surface);
	assert(tx->n_surfaces < sizeof(tx->surfaces) / sizeof(tx->surfaces[0]));
	tx->surfaces[tx->n_surfaces++] = data;
}

static void tx_handle_registry_global(void *data, struct wl_registry *registry,
		uint32_t name, const char *interface, uint32_t version) {
	struct tx *tx = data;
	if (strcmp(interface, wl_compositor_interface.name) == 0) {
		// Version 3 is where wl_surface.set_buffer_scale arrives, which is the
		// double-buffered state these commits carry.
		assert(version >= 3);
		tx->compositor = wl_registry_bind(registry, name,
			&wl_compositor_interface, version);
	} else if (strcmp(interface, wl_subcompositor_interface.name) == 0) {
		tx->subcompositor = wl_registry_bind(registry, name,
			&wl_subcompositor_interface, version);
	} else if (strcmp(interface, wp_presentation_interface.name) == 0) {
		tx->presentation_name = name;
	} else if (strcmp(interface, wp_viewporter_interface.name) == 0) {
		tx->viewporter_name = name;
	} else if (strcmp(interface, wp_color_representation_manager_v1_interface.name) == 0) {
		tx->color_repr_name = name;
	} else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
		tx->xdg_shell_name = name;
	} else if (strcmp(interface, wp_color_manager_v1_interface.name) == 0) {
		tx->color_manager_name = name;
	} else if (strcmp(interface, wl_shm_interface.name) == 0) {
		tx->shm_name = name;
	} else if (strcmp(interface, ext_session_lock_manager_v1_interface.name) == 0) {
		tx->lock_manager_name = name;
	} else if (strcmp(interface, wl_output_interface.name) == 0) {
		tx->output_name = name;
	} else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0) {
		tx->layer_shell_name = name;
	}
}

static void tx_handle_registry_global_remove(void *data,
		struct wl_registry *registry, uint32_t name) {
	// Nothing here is ever removed.
}

static const struct wl_registry_listener tx_registry_listener = {
	.global = tx_handle_registry_global,
	.global_remove = tx_handle_registry_global_remove,
};

// Carry both directions forward until they settle: requests out, server
// dispatch (which is also where deferral sync files become readable), events
// back. Nothing may block, so the read side is polled with a zero timeout and
// cancelled when there is nothing there.
static void tx_pump(struct tx *tx) {
	for (int i = 0; i < 4; i++) {
		wl_display_flush(tx->conn);
		wl_event_loop_dispatch(tx->loop, 0);
		wl_display_flush_clients(tx->server);

		while (wl_display_prepare_read(tx->conn) != 0) {
			assert(wl_display_dispatch_pending(tx->conn) >= 0);
		}
		struct pollfd pfd = {
			.fd = wl_display_get_fd(tx->conn),
			.events = POLLIN,
		};
		if (poll(&pfd, 1, 0) > 0) {
			assert(wl_display_read_events(tx->conn) == 0);
		} else {
			wl_display_cancel_read(tx->conn);
		}
		assert(wl_display_dispatch_pending(tx->conn) >= 0);
	}
	// A protocol error here would otherwise show up as a mysteriously
	// unchanged assertion further down.
	assert(wl_display_get_error(tx->conn) == 0);
}

// What the server sees: which surface applied a commit, in what order, and
// what the child's state was at the moment the parent's commit was applied.
struct tx_watch {
	struct wlr_surface *surface;
	struct wl_listener commit;
	int order; // 0 until this surface has applied a commit
};

static int tx_order;
static struct tx_watch tx_parent, tx_child;
static int32_t tx_child_scale_when_parent_applied;

static void tx_handle_watch_commit(struct wl_listener *listener, void *data) {
	struct tx_watch *watch = wl_container_of(listener, watch, commit);
	watch->order = ++tx_order;
	if (watch == &tx_parent) {
		tx_child_scale_when_parent_applied = tx_child.surface->current.scale;
	}
}

// A watch for the sections that follow more than two surfaces at once; unlike
// tx_handle_watch_commit() it records order only, with no special case.
static void tx_handle_watch2_commit(struct wl_listener *listener, void *data) {
	struct tx_watch *watch = wl_container_of(listener, watch, commit);
	watch->order = ++tx_order;
}

// Stands in for the implicit-fence path in surface_handle_commit(): when armed,
// the child's next commit is deferred on a descriptor the test controls. It
// runs from the client_commit signal, which is after the subcompositor has
// taken its own cached-state lock for this commit — the same ordering the
// production call site has.
static struct wlr_surface *tx_defer_surface;
static struct wl_event_loop *tx_defer_loop;
static int tx_defer_fence_fd = -1;

static void tx_handle_child_client_commit(struct wl_listener *listener,
		void *data) {
	if (tx_defer_fence_fd < 0) {
		return;
	}
	int fds[1] = { tx_defer_fence_fd };
	tx_defer_fence_fd = -1;
	commit_deferral_defer_pending_on_fences(tx_defer_surface, tx_defer_loop,
		fds, 1, 0);
}

static struct wl_listener tx_child_client_commit = {
	.notify = tx_handle_child_client_commit,
};

// The same thing, but attachable to any number of surfaces at once, which the
// sibling and nested-chain sections need. Arm by setting `fence_fd`; the next
// commit of that surface is deferred on it and the arm is consumed.
struct tx_defer_hook {
	struct wl_listener client_commit;
	struct wlr_surface *surface;
	int fence_fd;
};

static void tx_handle_hook_client_commit(struct wl_listener *listener,
		void *data) {
	struct tx_defer_hook *hook =
		wl_container_of(listener, hook, client_commit);
	if (hook->fence_fd < 0) {
		return;
	}
	int fds[1] = { hook->fence_fd };
	hook->fence_fd = -1;
	commit_deferral_defer_pending_on_fences(hook->surface, tx_defer_loop,
		fds, 1, commit_deferral_buffer_bytes(hook->surface->pending.buffer));
}

static void tx_defer_hook_init(struct tx_defer_hook *hook,
		struct wlr_surface *surface) {
	hook->surface = surface;
	hook->fence_fd = -1;
	hook->client_commit.notify = tx_handle_hook_client_commit;
	wl_signal_add(&surface->events.client_commit, &hook->client_commit);
}

static void test_detached_cache_charges(struct tx *tx, bool fence_successor) {
	size_t base = tx->n_surfaces;
	struct wl_surface *parent = wl_compositor_create_surface(tx->compositor);
	struct wl_surface *child = wl_compositor_create_surface(tx->compositor);
	struct wl_surface *sibling = wl_compositor_create_surface(tx->compositor);
	struct wl_subsurface *child_role =
		wl_subcompositor_get_subsurface(tx->subcompositor, child, parent);
	struct wl_subsurface *sibling_role =
		wl_subcompositor_get_subsurface(tx->subcompositor, sibling, parent);
	tx_pump(tx);
	struct wlr_surface *parent_server = tx->surfaces[base];
	struct wlr_surface *child_server = tx->surfaces[base + 1];
	struct wlr_surface *sibling_server = tx->surfaces[base + 2];
	struct tx_defer_hook child_hook, parent_hook;
	tx_defer_hook_init(&child_hook, child_server);
	tx_defer_hook_init(&parent_hook, parent_server);
	int child_fence[2], parent_fence[2];
	assert(pipe(child_fence) == 0);

	uint32_t compositor_lock = wlr_surface_lock_pending(parent_server);
	child_hook.fence_fd = child_fence[0];
	wl_surface_commit(child);
	wl_surface_commit(sibling);
	wl_surface_commit(parent);
	tx_pump(tx);

	// The second parent update claims a second sibling update. The third
	// sibling update follows that transaction in its own FIFO.
	if (fence_successor) {
		assert(pipe(parent_fence) == 0);
		parent_hook.fence_fd = parent_fence[0];
	}
	wl_surface_commit(sibling);
	wl_surface_commit(parent);
	wl_subsurface_set_desync(sibling_role);
	wl_surface_commit(sibling);
	tx_pump(tx);
	assert(commit_deferral_cached_count(child_server) == 1);
	assert(commit_deferral_cached_count(parent_server) == 2);
	assert(commit_deferral_cached_count(sibling_server) == 3);

	wl_subsurface_destroy(child_role);
	tx_pump(tx);
	assert(wl_list_length(&parent_server->cached) == 2);
	assert(wl_list_length(&sibling_server->cached) == 3);
	assert(commit_deferral_cached_count(child_server) == 1);
	assert(commit_deferral_cached_count(parent_server) == (fence_successor ? 1u : 0u));
	assert(commit_deferral_cached_count(sibling_server) == (fence_successor ? 2u : 0u));

	assert(write(child_fence[1], "x", 1) == 1);
	tx_pump(tx);
	assert(wl_list_empty(&child_server->cached));
	if (fence_successor) {
		assert(commit_deferral_cached_count(parent_server) == 1);
		assert(commit_deferral_cached_count(sibling_server) == 2);
		assert(write(parent_fence[1], "x", 1) == 1);
		tx_pump(tx);
		close(parent_fence[1]);
	}
	assert(commit_deferral_cached_count(parent_server) == 0);
	assert(commit_deferral_cached_count(sibling_server) == 0);
	assert(wl_list_length(&parent_server->cached) == 2);
	wlr_surface_unlock_cached(parent_server, compositor_lock);
	assert(wl_list_empty(&parent_server->cached) && wl_list_empty(&sibling_server->cached));
	close(child_fence[1]);
	wl_list_remove(&child_hook.client_commit.link);
	wl_list_remove(&parent_hook.client_commit.link);
	wl_subsurface_destroy(sibling_role);
	wl_surface_destroy(child);
	wl_surface_destroy(sibling);
	wl_surface_destroy(parent);
	tx_pump(tx);
}

static void handle_discarded(void *data, struct wp_presentation_feedback *feedback) {
	bool *discarded = data;
	*discarded = true;
	wp_presentation_feedback_destroy(feedback);
}

static const struct wp_presentation_feedback_listener feedback_listener = {
	.discarded = handle_discarded,
};

static void commit_with_failed_fence(struct tx *tx, struct wl_surface *surface,
		struct tx_defer_hook *hook) {
	int fds[2];
	assert(pipe(fds) == 0);
	hook->fence_fd = fds[0];
	wl_surface_commit(surface);
	tx_pump(tx);
	close(fds[1]);
	tx_pump(tx);
}

static void attach_with_partial_damage(struct wl_surface *surface,
		struct wlr_surface *server, struct wlr_buffer *buffer) {
	fake_attach_pending(server, buffer, buffer->width, buffer->height);
	pixman_region32_clear(&server->pending.surface_damage);
	pixman_region32_clear(&server->pending.buffer_damage);
	wl_surface_damage_buffer(surface, 1, 1, 2, 2);
}

// A protocol error closes its client, so each case gets a separate connection.
static void test_color_format_at_commit(struct tx *host, bool metadata_only) {
	struct tx tx = { .server = host->server, .loop = host->loop };
	int sv[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	tx.client = wl_client_create(tx.server, sv[0]);
	tx.conn = wl_display_connect_to_fd(sv[1]);
	assert(tx.client && tx.conn);
	struct wl_registry *registry = wl_display_get_registry(tx.conn);
	wl_registry_add_listener(registry, &tx_registry_listener, &tx);
	tx_pump(&tx);
	struct wl_shm *shm = wl_registry_bind(registry, tx.shm_name, &wl_shm_interface, 1);
	struct wp_color_representation_manager_v1 *manager = wl_registry_bind(registry,
		tx.color_repr_name, &wp_color_representation_manager_v1_interface, 1);
	struct wl_surface *surface = wl_compositor_create_surface(tx.compositor);
	int fd = anon_file_fd();
	assert(ftruncate(fd, 4) == 0);
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, 4);
	close(fd);
	struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, 1, 1, 4,
		WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	tx_pump(&tx);
	struct wlr_surface *server = wlr_surface_from_resource(wl_client_get_object(tx.client,
		wl_proxy_get_id((struct wl_proxy *)surface)));
	wl_surface_attach(surface, buffer, 0, 0);
	if (metadata_only) {
		struct tx_defer_hook hook;
		tx_defer_hook_init(&hook, server);
		commit_with_failed_fence(&tx, surface, &hook);
		wl_list_remove(&hook.client_commit.link);
		assert(server->current.committed & WLR_SURFACE_STATE_BUFFER_DISCARDED);
	} else {
		wlr_surface_lock_pending(server);
	}
	struct wp_color_representation_surface_v1 *color =
		wp_color_representation_manager_v1_get_surface(manager, surface);
	wp_color_representation_surface_v1_set_coefficients_and_range(color,
		WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT709,
		WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_LIMITED);
	wl_surface_commit(surface);
	assert(wl_display_flush(tx.conn) >= 0);
	wl_event_loop_dispatch(tx.loop, 0);
	wl_display_flush_clients(tx.server);
	struct pollfd readable = { .fd = wl_display_get_fd(tx.conn), .events = POLLIN };
	assert(poll(&readable, 1, 0) == 1);
	assert(wl_display_dispatch(tx.conn) == -1);
	const struct wl_interface *interface = NULL;
	assert(wl_display_get_protocol_error(tx.conn, &interface, NULL) ==
		WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_PIXEL_FORMAT);
	assert(interface == &wp_color_representation_surface_v1_interface);
	wp_color_representation_surface_v1_destroy(color);
	wp_color_representation_manager_v1_destroy(manager);
	wl_buffer_destroy(buffer);
	wl_surface_destroy(surface);
	wl_shm_destroy(shm);
	wl_subcompositor_destroy(tx.subcompositor);
	wl_compositor_destroy(tx.compositor);
	wl_registry_destroy(registry);
	wl_display_disconnect(tx.conn);
}

static void test_discarded_resize(struct tx *tx, struct wl_registry *registry) {
	const struct wlr_color_representation_v1_coeffs_and_range bt709 = {
		.coeffs = WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT709,
		.range = WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_LIMITED,
	};
	const enum wp_color_representation_surface_v1_alpha_mode alpha =
		WP_COLOR_REPRESENTATION_SURFACE_V1_ALPHA_MODE_PREMULTIPLIED_ELECTRICAL;
	const struct wlr_color_representation_v1_options options = {
		.supported_alpha_modes = &alpha,
		.supported_alpha_modes_len = 1,
		.supported_coeffs_and_ranges = &bt709,
		.supported_coeffs_and_ranges_len = 1,
	};
	assert(wlr_color_representation_manager_v1_create(tx->server, 1, &options));
	assert(wlr_presentation_create(tx->server, NULL, 1));
	assert(wlr_viewporter_create(tx->server));
	tx_pump(tx);
	struct wp_presentation *presentation = wl_registry_bind(registry,
		tx->presentation_name, &wp_presentation_interface, 1);
	struct wp_viewporter *viewporter = wl_registry_bind(registry,
		tx->viewporter_name, &wp_viewporter_interface, 1);
	struct wp_color_representation_manager_v1 *color_manager = wl_registry_bind(registry,
		tx->color_repr_name, &wp_color_representation_manager_v1_interface, 1);
	size_t index = tx->n_surfaces;
	struct wl_surface *surface = wl_compositor_create_surface(tx->compositor);
	struct wp_viewport *viewport = wp_viewporter_get_viewport(viewporter, surface);
	struct wp_color_representation_surface_v1 *color =
		wp_color_representation_manager_v1_get_surface(color_manager, surface);
	tx_pump(tx);
	struct wlr_surface *server = tx->surfaces[index];
	static const struct wlr_surface_role role = { .name = "test", .no_object = true };
	assert(wlr_surface_set_role(server, &role, server->resource, 0));

	struct wlr_buffer original, dropped, replacement;
	wlr_buffer_init(&original, &fake_buffer_impl, 321, 241);
	fake_attach_pending(server, &original, 321, 241);
	wl_surface_commit(surface);
	tx_pump(tx);
	assert(server->current.width == 321);

	struct tx_defer_hook hook;
	tx_defer_hook_init(&hook, server);
	struct wl_region *opaque = wl_compositor_create_region(tx->compositor);
	wl_region_add(opaque, 0, 0, 300, 200);
	wl_surface_set_opaque_region(surface, opaque);
	wl_region_destroy(opaque);
	wl_surface_set_buffer_scale(surface, 2);
	wp_color_representation_surface_v1_set_coefficients_and_range(color, bt709.coeffs, bt709.range);
	wp_viewport_set_source(viewport, 0, 0, wl_fixed_from_int(350), wl_fixed_from_int(250));
	wlr_buffer_init(&dropped, &fake_buffer_impl, 800, 600);
	fake_attach_pending(server, &dropped, 800, 600);
	struct wp_presentation_feedback *feedback = wp_presentation_feedback(presentation, surface);
	bool discarded = false;
	wp_presentation_feedback_add_listener(feedback, &feedback_listener, &discarded);
	commit_with_failed_fence(tx, surface, &hook);
	assert(discarded);
	assert(!pixman_region32_contains_point(&server->opaque_region, 10, 10, NULL));
	assert(server->current.buffer_width == 321 && server->current.width == 321);
	assert(server->current.scale == 1 && !server->current.viewport.has_src);
	assert(wlr_color_representation_v1_get_surface_state(server)->coefficients == 0);
	// Check ordinary buffer-scale validation without a viewport as well.
	wl_fixed_t unset = wl_fixed_from_int(-1);
	wp_viewport_set_source(viewport, unset, unset, unset, unset);
	wl_surface_commit(surface);
	tx_pump(tx);

	// The crop fits the submitted 800x600 buffer at scale 2.
	wp_viewport_set_source(viewport, 0, 0, wl_fixed_from_int(300), wl_fixed_from_int(200));
	wl_surface_commit(surface);
	tx_pump(tx);
	assert(server->current.width == 321 && !server->current.viewport.has_src);

	uint32_t seq = wlr_surface_lock_pending(server);
	wlr_buffer_init(&replacement, &fake_buffer_impl, 800, 600);
	attach_with_partial_damage(surface, server, &replacement);
	wl_surface_commit(surface);
	tx_pump(tx);
	wlr_surface_unlock_cached(server, seq);
	assert(server->current.scale == 2 && server->current.viewport.has_src);
	assert(!(server->current.committed & WLR_SURFACE_STATE_BUFFER_DISCARDED));
	assert(wlr_color_representation_v1_get_surface_state(server)->coefficients == bt709.coeffs);
	assert(server->current.width == 300 && server->current.height == 200);
	assert(pixman_region32_contains_point(&server->opaque_region, 10, 10, NULL));
	pixman_box32_t entire = { 0, 0, 800, 600 };
	assert(pixman_region32_contains_rectangle(&server->buffer_damage, &entire) == PIXMAN_REGION_IN);

	// Repeated drops at the same size must accumulate the need for a
	// full repaint. A direct (uncached) commit and an explicit unmap
	// each end the fallback.
	for (int i = 0; i < 2; i++) {
		fake_attach_pending(server, &dropped, 800, 600);
		commit_with_failed_fence(tx, surface, &hook);
	}
	attach_with_partial_damage(surface, server, &replacement);
	wl_surface_commit(surface);
	tx_pump(tx);
	assert(pixman_region32_contains_rectangle(&server->buffer_damage,
		&entire) == PIXMAN_REGION_IN);
	assert(!(server->current.committed & WLR_SURFACE_STATE_BUFFER_DISCARDED));

	fake_attach_pending(server, &dropped, 800, 600);
	commit_with_failed_fence(tx, surface, &hook);
	wl_surface_attach(surface, NULL, 0, 0);
	wl_surface_commit(surface);
	tx_pump(tx);
	assert(server->current.committed & WLR_SURFACE_STATE_BUFFER);
	assert(!(server->current.committed & WLR_SURFACE_STATE_BUFFER_DISCARDED));
	assert(!wlr_surface_state_has_buffer(&server->current));
	assert(server->current.width == 0 && server->current.height == 0);

	wlr_buffer_drop(&original);
	wlr_buffer_drop(&dropped);
	wlr_buffer_drop(&replacement);
	wl_list_remove(&hook.client_commit.link);
	wp_color_representation_surface_v1_destroy(color);
	wp_color_representation_manager_v1_destroy(color_manager);
	wp_viewport_destroy(viewport);
	wp_viewporter_destroy(viewporter);
	wp_presentation_destroy(presentation);
	wl_surface_destroy(surface);
	tx_pump(tx);
}

// One member of a synchronized update is waiting. A separate surface in
// the same client then consumes the byte budget. Test both directions:
// a fenced child, and a fenced parent with an otherwise-ready child.
static void test_atomic_buffer_budget(struct tx *tx, bool fence_on_parent) {
	size_t index = tx->n_surfaces;
	struct wl_surface *parent = wl_compositor_create_surface(tx->compositor);
	struct wl_surface *child = wl_compositor_create_surface(tx->compositor);
	struct wl_surface *other = wl_compositor_create_surface(tx->compositor);
	struct wl_subsurface *sub = wl_subcompositor_get_subsurface(tx->subcompositor, child, parent);
	tx_pump(tx);
	struct wlr_surface *p = tx->surfaces[index], *c = tx->surfaces[index + 1];
	struct wlr_surface *o = tx->surfaces[index + 2];

	struct wlr_buffer old, next, large;
	wlr_buffer_init(&old, &fake_buffer_impl, 40, 40);
	wlr_buffer_init(&next, &fake_buffer_impl, 80, 80);
	wlr_buffer_init(&large, &fake_buffer_impl, 8192, 8192);
	assert(commit_deferral_buffer_bytes(&large) == COMMIT_DEFERRAL_MAX_CLIENT_BYTES);
	fake_attach_pending(c, &old, 40, 40);
	fake_attach_pending(p, &old, 40, 40);
	wl_surface_commit(child);
	wl_surface_commit(parent);
	tx_pump(tx);

	int fence[2], pressure[2];
	assert(pipe(fence) == 0 && pipe(pressure) == 0);
	struct tx_defer_hook member, other_hook;
	tx_defer_hook_init(&member, fence_on_parent ? p : c);
	tx_defer_hook_init(&other_hook, o);
	member.fence_fd = fence[0];
	fake_attach_pending(c, &next, 80, 80);
	fake_attach_pending(p, &next, 80, 80);
	wl_surface_commit(child);
	wl_surface_commit(parent);
	tx_pump(tx);
	assert(p->current.width == 40 && c->current.width == 40);

	other_hook.fence_fd = pressure[0];
	fake_attach_pending(o, &large, large.width, large.height);
	wl_surface_commit(other);
	tx_pump(tx);
	assert(p->current.width == 40 && c->current.width == 40);
	assert(o->current.committed & WLR_SURFACE_STATE_BUFFER_DISCARDED);
	assert(write(fence[1], "x", 1) == 1);
	tx_pump(tx);
	assert(p->current.width == 80 && c->current.width == 80);

	close(fence[1]);
	close(pressure[1]);

	// Readiness may precede the event loop's fd callback. An immediately
	// reclaimable wait must not force a resource error for an atomic update.
	struct wlr_buffer oversize;
	wlr_buffer_init(&oversize, &fake_buffer_impl, 8193, 8192);
	assert(commit_deferral_buffer_bytes(&oversize) > COMMIT_DEFERRAL_MAX_CLIENT_BYTES);
	int ready[2];
	assert(pipe(ready) == 0 && write(ready[1], "x", 1) == 1);
	member.fence_fd = ready[0];
	struct wlr_buffer *cb = fence_on_parent ? &next : &oversize;
	struct wlr_buffer *pb = fence_on_parent ? &oversize : &next;
	fake_attach_pending(c, cb, cb->width, cb->height);
	fake_attach_pending(p, pb, pb->width, pb->height);
	wl_surface_commit(child);
	wl_surface_commit(parent);
	tx_pump(tx);
	assert(p->current.width == pb->width && c->current.width == cb->width);
	wlr_buffer_drop(&oversize);
	close(ready[1]);

	// Destroying the subsurface removes the parent's only captured child.
	// A subsequent fence error can discard the now-independent parent.
	int detached[2];
	int retained_width = p->current.width;
	if (fence_on_parent) {
		assert(pipe(detached) == 0);
		member.fence_fd = detached[0];
		fake_attach_pending(c, &old, 40, 40);
		fake_attach_pending(p, &old, 40, 40);
		wl_surface_commit(child);
		wl_surface_commit(parent);
		tx_pump(tx);
	}
	wl_subsurface_destroy(sub);
	tx_pump(tx);
	if (fence_on_parent) {
		close(detached[1]);
		tx_pump(tx);
		assert(p->current.width == retained_width);
		assert(p->current.committed & WLR_SURFACE_STATE_BUFFER_DISCARDED);
	}

	wl_list_remove(&member.client_commit.link);
	wl_list_remove(&other_hook.client_commit.link);
	wl_surface_destroy(child);
	wl_surface_destroy(parent);
	wl_surface_destroy(other);
	tx_pump(tx);
	wlr_buffer_drop(&old);
	wlr_buffer_drop(&next);
	wlr_buffer_drop(&large);
}

enum rejection_reason {
	EXCEED_BUDGET,
	ACQUIRE_ERROR,
	DISCARD_NO_MEMORY,
};

struct discard_failure {
	struct wl_listener destroy;
	struct wlr_buffer *buffer;
	bool checked;
};

static void check_failed_discard(struct wl_listener *listener, void *data) {
	struct discard_failure *check = wl_container_of(listener, check, destroy);
	// Client teardown starts with both pairs intact.
	assert(check->buffer->n_locks == 4);
	check->checked = true;
	wl_list_remove(&check->destroy.link);
}

// A client gets an explicit error if its atomic update cannot be retained
// or its acquire fails. Other clients on the display continue dispatching.
static void test_atomic_rejection(struct tx *tx, enum rejection_reason reason) {
	struct tx peer = { .server = tx->server, .loop = tx->loop };
	int pair[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
	peer.client = wl_client_create(tx->server, pair[0]);
	peer.conn = wl_display_connect_to_fd(pair[1]);
	assert(peer.client && peer.conn);
	struct wl_registry *registry = wl_display_get_registry(peer.conn);
	wl_registry_add_listener(registry, &tx_registry_listener, &peer);
	tx_pump(&peer);

	size_t index = tx->n_surfaces;
	struct wl_surface *parent = wl_compositor_create_surface(peer.compositor);
	struct wl_surface *child = wl_compositor_create_surface(peer.compositor);
	struct wl_subsurface *sub = wl_subcompositor_get_subsurface(peer.subcompositor, child, parent);
	tx_pump(&peer);
	struct wlr_surface *p = tx->surfaces[index], *c = tx->surfaces[index + 1];
	struct wlr_buffer buffer;
	wlr_buffer_init(&buffer, &fake_buffer_impl, 40, 40);
	struct discard_failure check = { .destroy.notify = check_failed_discard, .buffer = &buffer };
	fake_attach_pending(c, &buffer, 40, 40);
	int fence[2], pressure[2];
	assert(pipe(fence) == 0);
	size_t bytes = reason == ACQUIRE_ERROR ? commit_deferral_buffer_bytes(&buffer) :
		COMMIT_DEFERRAL_MAX_CLIENT_BYTES + (reason == EXCEED_BUDGET);
	commit_deferral_defer_pending_on_fences(c, tx->loop, fence, 1, bytes);
	wl_surface_commit(child);
	if (reason != EXCEED_BUDGET) {
		fake_attach_pending(p, &buffer, 40, 40);
		wl_surface_commit(parent);
		tx_pump(&peer);
		assert(c->current.width == 0 && p->current.width == 0);
	}
	if (reason == ACQUIRE_ERROR) {
		close(fence[1]);
	} else if (reason == DISCARD_NO_MEMORY) {
		// The second pair supersedes the first and puts the client one
		// byte over budget. Fail before either old buffer can be stripped.
		assert(pipe(pressure) == 0);
		fake_attach_pending(c, &buffer, 40, 40);
		wl_surface_commit(child);
		tx_pump(&peer);
		fake_attach_pending(p, &buffer, 40, 40);
		commit_deferral_defer_pending_on_fences(p, tx->loop, pressure, 1, 1);
		wl_surface_commit(parent);
		wl_client_add_destroy_listener(peer.client, &check.destroy);
		fail_discard_reservation = true;
	}

	wl_display_flush(peer.conn);
	wl_event_loop_dispatch(tx->loop, 0);
	wl_display_flush_clients(tx->server);
	struct pollfd error_fd = { .fd = wl_display_get_fd(peer.conn), .events = POLLIN };
	assert(poll(&error_fd, 1, 0) == 1);
	assert(wl_display_dispatch(peer.conn) < 0);
	const struct wl_interface *iface = NULL;
	uint32_t expected = reason == DISCARD_NO_MEMORY ?
		WL_DISPLAY_ERROR_NO_MEMORY : WL_DISPLAY_ERROR_IMPLEMENTATION;
	assert(wl_display_get_protocol_error(peer.conn, &iface, NULL) == expected);
	assert(iface == &wl_display_interface);
	if (reason == DISCARD_NO_MEMORY) {
		assert(!fail_discard_reservation);
		close(pressure[1]);
	}
	if (reason != ACQUIRE_ERROR) {
		close(fence[1]);
	}
	wl_proxy_destroy((struct wl_proxy *)sub);
	wl_proxy_destroy((struct wl_proxy *)child);
	wl_proxy_destroy((struct wl_proxy *)parent);
	wl_proxy_destroy((struct wl_proxy *)peer.compositor);
	wl_proxy_destroy((struct wl_proxy *)peer.subcompositor);
	wl_registry_destroy(registry);
	wl_display_disconnect(peer.conn);
	tx_pump(tx);
	assert(check.checked == (reason == DISCARD_NO_MEMORY));
	assert(buffer.n_locks == 0);
	wlr_buffer_drop(&buffer);
}

// A client whose atomic update exceeds its byte budget receives an error and
// is destroyed. Destroying an earlier parent surface during that teardown runs
// enforcement again while the update is still charged. The display resource
// is already gone by then, so nothing may be posted.
static void test_budget_error_teardown(struct tx *tx) {
	struct tx peer = { .server = tx->server, .loop = tx->loop };
	int pair[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
	peer.client = wl_client_create(tx->server, pair[0]);
	peer.conn = wl_display_connect_to_fd(pair[1]);
	assert(peer.client && peer.conn);
	struct wl_registry *registry = wl_display_get_registry(peer.conn);
	wl_registry_add_listener(registry, &tx_registry_listener, &peer);
	tx_pump(&peer);

	struct wl_surface *earlier_parent = wl_compositor_create_surface(peer.compositor);
	struct wl_surface *earlier_child = wl_compositor_create_surface(peer.compositor);
	struct wl_subsurface *earlier_sub = wl_subcompositor_get_subsurface(
		peer.subcompositor, earlier_child, earlier_parent);
	size_t index = tx->n_surfaces + 2;
	struct wl_surface *parent = wl_compositor_create_surface(peer.compositor);
	struct wl_surface *child = wl_compositor_create_surface(peer.compositor);
	struct wl_subsurface *sub = wl_subcompositor_get_subsurface(peer.subcompositor, child, parent);
	tx_pump(&peer);
	struct wlr_surface *c = tx->surfaces[index + 1];

	struct wlr_buffer buffer;
	wlr_buffer_init(&buffer, &fake_buffer_impl, 40, 40);
	fake_attach_pending(c, &buffer, 40, 40);
	int fence[2];
	assert(pipe(fence) == 0);
	commit_deferral_defer_pending_on_fences(c, tx->loop, fence, 1,
		COMMIT_DEFERRAL_MAX_CLIENT_BYTES + 1);
	wl_surface_commit(child);

	wl_display_flush(peer.conn);
	wl_event_loop_dispatch(tx->loop, 0);
	wl_display_flush_clients(tx->server);
	struct pollfd error_fd = { .fd = wl_display_get_fd(peer.conn), .events = POLLIN };
	assert(poll(&error_fd, 1, 0) == 1);
	assert(wl_display_dispatch(peer.conn) < 0);
	assert(wl_display_get_protocol_error(peer.conn, NULL, NULL) ==
		WL_DISPLAY_ERROR_IMPLEMENTATION);

	close(fence[1]);
	wl_proxy_destroy((struct wl_proxy *)sub);
	wl_proxy_destroy((struct wl_proxy *)child);
	wl_proxy_destroy((struct wl_proxy *)parent);
	wl_proxy_destroy((struct wl_proxy *)earlier_sub);
	wl_proxy_destroy((struct wl_proxy *)earlier_child);
	wl_proxy_destroy((struct wl_proxy *)earlier_parent);
	wl_proxy_destroy((struct wl_proxy *)peer.compositor);
	wl_proxy_destroy((struct wl_proxy *)peer.subcompositor);
	wl_registry_destroy(registry);
	wl_display_disconnect(peer.conn);
	tx_pump(tx);
	wlr_buffer_drop(&buffer);
}

struct hook_release {
	struct wl_listener destroy;
	struct tx_defer_hook *hook;
};

static void handle_hook_surface_destroy(struct wl_listener *listener, void *data) {
	struct hook_release *release = wl_container_of(listener, release, destroy);
	wl_list_remove(&release->hook->client_commit.link);
	wl_list_init(&release->hook->client_commit.link);
	wl_list_remove(&release->destroy.link);
	wl_list_init(&release->destroy.link);
}

static void hook_release_init(struct hook_release *release, struct tx_defer_hook *hook) {
	release->hook = hook;
	release->destroy.notify = handle_hook_surface_destroy;
	wl_signal_add(&hook->surface->events.destroy, &release->destroy);
}

// A client that keeps committing a parent and a synchronized overlay while its
// GPU work stalls queues more atomic updates than the deferral limits allow.
// Each newer frame supersedes the oldest, so the oldest is dropped as a whole:
// the client stays connected and the two surfaces never show different frames.
static void test_superseded_atomic_frames(struct tx *tx, bool fence_on_child) {
	struct tx peer = { .server = tx->server, .loop = tx->loop };
	int pair[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
	peer.client = wl_client_create(tx->server, pair[0]);
	peer.conn = wl_display_connect_to_fd(pair[1]);
	assert(peer.client && peer.conn);
	struct wl_registry *registry = wl_display_get_registry(peer.conn);
	wl_registry_add_listener(registry, &tx_registry_listener, &peer);
	tx_pump(&peer);

	size_t index = tx->n_surfaces;
	struct wl_surface *parent = wl_compositor_create_surface(peer.compositor);
	struct wl_surface *child = wl_compositor_create_surface(peer.compositor);
	struct wl_subsurface *sub = wl_subcompositor_get_subsurface(peer.subcompositor, child, parent);
	tx_pump(&peer);
	struct wlr_surface *p = tx->surfaces[index], *c = tx->surfaces[index + 1];

	enum { FRAMES = 5 * COMMIT_DEFERRAL_MAX_OUTSTANDING };
	struct wlr_buffer buffers[FRAMES];
	int parent_fences[FRAMES][2], child_fences[FRAMES][2];
	struct tx_defer_hook parent_hook, child_hook;
	tx_defer_hook_init(&parent_hook, p);
	tx_defer_hook_init(&child_hook, c);
	// Without the drop, the client is destroyed with its surfaces mid-test.
	struct hook_release parent_release, child_release;
	hook_release_init(&parent_release, &parent_hook);
	hook_release_init(&child_release, &child_hook);
	for (int i = 0; i < FRAMES; i++) {
		int size = 100 + i;
		wlr_buffer_init(&buffers[i], &fake_buffer_impl, size, size);
		assert(pipe(parent_fences[i]) == 0 && pipe(child_fences[i]) == 0);
		if (fence_on_child) {
			child_hook.fence_fd = child_fences[i][0];
		}
		fake_attach_pending(c, &buffers[i], size, size);
		wl_surface_commit(child);
		parent_hook.fence_fd = parent_fences[i][0];
		fake_attach_pending(p, &buffers[i], size, size);
		wl_surface_commit(parent);
		tx_pump(&peer);
		assert(wl_display_get_error(peer.conn) == 0);
		assert(p->current.width == c->current.width);
	}

	for (int i = 0; i < FRAMES; i++) {
		// A dropped frame's waiter has already closed its read end.
		(void)!write(parent_fences[i][1], "x", 1);
		(void)!write(child_fences[i][1], "x", 1);
		tx_pump(&peer);
		assert(p->current.width == c->current.width);
	}
	printf("superseded atomic frames (fence on child %d): %d frames, final %d/%d "
		"(want %d), client error %d (want 0)\n", fence_on_child, FRAMES,
		p->current.width, c->current.width, 100 + FRAMES - 1,
		wl_display_get_error(peer.conn));
	assert(wl_display_get_error(peer.conn) == 0);
	assert(p->current.width == 100 + FRAMES - 1);

	wl_list_remove(&parent_hook.client_commit.link);
	wl_list_remove(&child_hook.client_commit.link);
	wl_list_remove(&parent_release.destroy.link);
	wl_list_remove(&child_release.destroy.link);
	for (int i = 0; i < FRAMES; i++) {
		close(parent_fences[i][1]);
		close(child_fences[i][1]);
		if (!fence_on_child) {
			close(child_fences[i][0]);
		}
	}
	wl_subsurface_destroy(sub);
	wl_surface_destroy(child);
	wl_surface_destroy(parent);
	wl_compositor_destroy(peer.compositor);
	wl_subcompositor_destroy(peer.subcompositor);
	wl_registry_destroy(registry);
	tx_pump(&peer);
	wl_display_disconnect(peer.conn);
	tx_pump(tx);
	for (int i = 0; i < FRAMES; i++) {
		wlr_buffer_drop(&buffers[i]);
	}
}

// Only the discarded pair has a second fence. The unrelated compositor lock
// on that child must survive the discard, and neither discarded fence wakes.
static void test_discarded_layout(struct tx *tx) {
	size_t index = tx->n_surfaces;
	struct wl_surface *parent = wl_compositor_create_surface(tx->compositor);
	struct wl_surface *child = wl_compositor_create_surface(tx->compositor);
	struct wl_subsurface *sub = wl_subcompositor_get_subsurface(tx->subcompositor, child, parent);
	struct wl_surface *sibling = wl_compositor_create_surface(tx->compositor);
	struct wl_surface *leaf = wl_compositor_create_surface(tx->compositor);
	struct wl_surface *late = wl_compositor_create_surface(tx->compositor);
	struct wl_subsurface *sibling_sub =
		wl_subcompositor_get_subsurface(tx->subcompositor, sibling, parent);
	struct wl_subsurface *leaf_sub = wl_subcompositor_get_subsurface(tx->subcompositor, leaf, sibling);
	struct wl_subsurface *late_sub = NULL;
	tx_pump(tx);
	struct wlr_surface *p = tx->surfaces[index], *c = tx->surfaces[index + 1];
	struct wlr_subsurface *role = wlr_subsurface_try_from_wlr_surface(c);
	assert(role);

	enum { FRAMES = COMMIT_DEFERRAL_MAX_OUTSTANDING + 1 };
	struct wlr_buffer buffers[FRAMES];
	int fences[FRAMES][2], child_fence[2];
	uint32_t lock = 0;
	for (int i = 0; i < FRAMES; i++) {
		int size = 100 + i;
		wlr_buffer_init(&buffers[i], &fake_buffer_impl, size, size);
		fake_attach_pending(c, &buffers[i], size, size);
		if (i <= 1) {
			// The replacement omits this unchanged nested layout.
			wl_surface_commit(sibling);
		}
		if (i == 1) {
			late_sub = wl_subcompositor_get_subsurface(tx->subcompositor, late, child);
			wl_surface_commit(late);
			assert(pipe(child_fence) == 0);
			lock = wlr_surface_lock_pending(c);
			commit_deferral_defer_pending_on_fences(c, tx->loop, child_fence, 1, 0);
			wl_subsurface_set_position(sub, -20, 3);
			wl_subsurface_place_below(sub, parent);
		}
		wl_surface_commit(child);
		assert(pipe(fences[i]) == 0);
		fake_attach_pending(p, &buffers[i], size, size);
		commit_deferral_defer_pending_on_fences(p, tx->loop, fences[i], 1, 0);
		wl_surface_commit(parent);
		if (i == 1) {
			// This bufferless update inherits the discarded layout.
			wl_surface_commit(parent);
		}
		tx_pump(tx);
	}
	assert(buffers[1].n_locks == 0);
	assert(!fd_is_open(fences[1][0]) && !fd_is_open(child_fence[0]));
	assert(write(fences[0][1], "x", 1) == 1);
	tx_pump(tx);
	assert(p->current.seq == 1 && c->current.seq == 1);
	wlr_surface_map(p);
	wlr_surface_unlock_cached(c, lock);
	assert(p->current.seq == 3 && c->current.seq == 2);
	assert(p->current.width == 100 && c->current.width == 100);
	assert(role->current.x == 0 && role->current.y == 0);
	assert(p->current.subsurfaces_above.next == &role->current.link);
	assert(wl_list_empty(&p->current.subsurfaces_below));
	struct wlr_subsurface *late_role = wlr_subsurface_try_from_wlr_surface(tx->surfaces[index + 4]);
	assert(late_role && !late_role->added && wl_list_empty(&late_role->surface->cached));
	struct wlr_box displayed, submitted;
	wlr_surface_get_extents(p, &displayed);
	surface_get_extents(p, &submitted, true);
	assert(displayed.x == 0 && displayed.width == 100);
	assert(submitted.x == -20 && submitted.width == 121);

	// The replacement never repeated either layout request.
	for (int i = 2; i < FRAMES; i++) {
		assert(write(fences[i][1], "x", 1) == 1);
		tx_pump(tx);
		assert(p->current.width == 100 + i && c->current.width == 100 + i);
		assert(role->current.x == -20 && role->current.y == 3);
		assert(p->current.subsurfaces_below.next == &role->current.link);
		assert(wl_list_length(&p->current.subsurfaces_above) == 1);
		assert(late_role->added);
	}
	assert(wl_list_empty(&p->cached) && wl_list_empty(&c->cached));
	close(child_fence[1]);
	for (int i = 0; i < FRAMES; i++) {
		close(fences[i][1]);
		wlr_buffer_drop(&buffers[i]);
	}
	wl_subsurface_destroy(late_sub);
	wl_subsurface_destroy(leaf_sub);
	wl_subsurface_destroy(sibling_sub);
	wl_surface_destroy(late);
	wl_surface_destroy(leaf);
	wl_surface_destroy(sibling);
	wl_subsurface_destroy(sub);
	wl_surface_destroy(child);
	wl_surface_destroy(parent);
	tx_pump(tx);
}

// The client commits child and parent on even frames and the parent alone on
// odd frames, so a child frame is replaced only two transactions later. The
// parent-only frames finish immediately and the others stall. The
// pair on screen must always be one the client committed: (n, n) after an even
// frame or (n, n - 1) after an odd one.
static bool committed_pair(int parent_width, int child_width) {
	if (parent_width == 0) {
		return child_width == 0;
	}
	int frame = parent_width - 100;
	return child_width == parent_width || (frame % 2 == 1 && child_width == parent_width - 1);
}

static void test_superseded_needs_next_transaction(struct tx *tx) {
	struct tx peer = { .server = tx->server, .loop = tx->loop };
	int pair[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
	peer.client = wl_client_create(tx->server, pair[0]);
	peer.conn = wl_display_connect_to_fd(pair[1]);
	assert(peer.client && peer.conn);
	struct wl_registry *registry = wl_display_get_registry(peer.conn);
	wl_registry_add_listener(registry, &tx_registry_listener, &peer);
	tx_pump(&peer);

	size_t index = tx->n_surfaces;
	struct wl_surface *parent = wl_compositor_create_surface(peer.compositor);
	struct wl_surface *child = wl_compositor_create_surface(peer.compositor);
	struct wl_subsurface *sub = wl_subcompositor_get_subsurface(peer.subcompositor, child, parent);
	tx_pump(&peer);
	struct wlr_surface *p = tx->surfaces[index], *c = tx->surfaces[index + 1];

	enum { FRAMES = 5 * COMMIT_DEFERRAL_MAX_OUTSTANDING };
	struct wlr_buffer buffers[FRAMES];
	int fences[FRAMES][2];
	struct tx_defer_hook hook;
	tx_defer_hook_init(&hook, p);
	struct hook_release release;
	hook_release_init(&release, &hook);
	int frames = 0;
	bool disconnected = false;
	for (; frames < FRAMES && !disconnected; frames++) {
		int i = frames;
		int size = 100 + i;
		wlr_buffer_init(&buffers[i], &fake_buffer_impl, size, size);
		assert(pipe(fences[i]) == 0);
		if (i % 2 == 0) {
			fake_attach_pending(c, &buffers[i], size, size);
			wl_surface_commit(child);
		}
		hook.fence_fd = fences[i][0];
		fake_attach_pending(p, &buffers[i], size, size);
		wl_surface_commit(parent);
		wl_display_flush(peer.conn);
		wl_event_loop_dispatch(tx->loop, 0);
		// Parent-only frames finish at once; frames with a child stall.
		if (i % 2 == 1) {
			(void)!write(fences[i][1], "x", 1);
			wl_event_loop_dispatch(tx->loop, 0);
		}
		wl_display_flush_clients(tx->server);
		struct pollfd pfd = { .fd = wl_display_get_fd(peer.conn), .events = POLLIN };
		if (poll(&pfd, 1, 0) == 1 && wl_display_dispatch(peer.conn) < 0) {
			disconnected = true;
			break;
		}
		assert(committed_pair(p->current.width, c->current.width));
	}
	if (!disconnected) {
		for (int i = 0; i < frames; i++) {
			// A dropped frame's waiter has already closed its read end.
			(void)!write(fences[i][1], "x", 1);
			tx_pump(&peer);
			assert(committed_pair(p->current.width, c->current.width));
		}
	}
	printf("superseded needs next transaction: %d frames, disconnected %d, "
		"final %d/%d\n", frames, disconnected, disconnected ? -1 : p->current.width,
		disconnected ? -1 : c->current.width);

	if (!disconnected) {
		wl_list_remove(&hook.client_commit.link);
		wl_list_remove(&release.destroy.link);
		wl_subsurface_destroy(sub);
		wl_surface_destroy(child);
		wl_surface_destroy(parent);
		wl_compositor_destroy(peer.compositor);
		wl_subcompositor_destroy(peer.subcompositor);
		wl_registry_destroy(registry);
		tx_pump(&peer);
	} else {
		wl_proxy_destroy((struct wl_proxy *)sub);
		wl_proxy_destroy((struct wl_proxy *)child);
		wl_proxy_destroy((struct wl_proxy *)parent);
		wl_proxy_destroy((struct wl_proxy *)peer.compositor);
		wl_proxy_destroy((struct wl_proxy *)peer.subcompositor);
		wl_registry_destroy(registry);
	}
	wl_display_disconnect(peer.conn);
	tx_pump(tx);
	for (int i = 0; i < frames + (disconnected ? 1 : 0) && i < FRAMES; i++) {
		close(fences[i][1]);
		wlr_buffer_drop(&buffers[i]);
	}
}

// A hidden overlay is a member of the frame that hides it. The client shows
// the child for four frames and hides it with a null attachment for the next
// four, so a dropped frame must keep the child in whichever state the frame
// still on the parent was committed with.
static bool child_hidden_in(int frame) {
	return (frame / 4) % 2 == 1;
}

static bool committed_visibility(struct wlr_surface *p, struct wlr_surface *c) {
	if (child_hidden_in(p->current.width - 100)) {
		return !wlr_surface_has_buffer(c);
	}
	return c->current.width == p->current.width;
}

static void test_superseded_null_attachment(struct tx *tx) {
	struct tx peer = { .server = tx->server, .loop = tx->loop };
	int pair[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
	peer.client = wl_client_create(tx->server, pair[0]);
	peer.conn = wl_display_connect_to_fd(pair[1]);
	assert(peer.client && peer.conn);
	struct wl_registry *registry = wl_display_get_registry(peer.conn);
	wl_registry_add_listener(registry, &tx_registry_listener, &peer);
	tx_pump(&peer);

	size_t index = tx->n_surfaces;
	struct wl_surface *parent = wl_compositor_create_surface(peer.compositor);
	struct wl_surface *child = wl_compositor_create_surface(peer.compositor);
	struct wl_subsurface *sub = wl_subcompositor_get_subsurface(peer.subcompositor, child, parent);
	tx_pump(&peer);
	struct wlr_surface *p = tx->surfaces[index], *c = tx->surfaces[index + 1];

	enum { FRAMES = 5 * COMMIT_DEFERRAL_MAX_OUTSTANDING };
	struct wlr_buffer buffers[FRAMES];
	int fences[FRAMES][2];
	struct tx_defer_hook hook;
	tx_defer_hook_init(&hook, p);
	struct hook_release release;
	hook_release_init(&release, &hook);
	for (int i = 0; i < FRAMES; i++) {
		int size = 100 + i;
		wlr_buffer_init(&buffers[i], &fake_buffer_impl, size, size);
		assert(pipe(fences[i]) == 0);
		if (child_hidden_in(i)) {
			wl_surface_attach(child, NULL, 0, 0);
		} else {
			fake_attach_pending(c, &buffers[i], size, size);
		}
		wl_surface_commit(child);
		// The first frame is on screen before the stall begins.
		if (i > 0) {
			hook.fence_fd = fences[i][0];
		}
		fake_attach_pending(p, &buffers[i], size, size);
		wl_surface_commit(parent);
		tx_pump(&peer);
		assert(wl_display_get_error(peer.conn) == 0);
		assert(committed_visibility(p, c));
	}

	for (int i = 1; i < FRAMES; i++) {
		// A dropped frame's waiter has already closed its read end.
		(void)!write(fences[i][1], "x", 1);
		tx_pump(&peer);
		assert(committed_visibility(p, c));
	}
	printf("superseded null attachment: %d frames, final parent %d (want %d), "
		"child mapped %d (want %d)\n", FRAMES, p->current.width, 100 + FRAMES - 1,
		wlr_surface_has_buffer(c), !child_hidden_in(FRAMES - 1));
	assert(p->current.width == 100 + FRAMES - 1);

	wl_list_remove(&hook.client_commit.link);
	wl_list_remove(&release.destroy.link);
	close(fences[0][0]);
	for (int i = 0; i < FRAMES; i++) {
		close(fences[i][1]);
	}
	wl_subsurface_destroy(sub);
	wl_surface_destroy(child);
	wl_surface_destroy(parent);
	wl_compositor_destroy(peer.compositor);
	wl_subcompositor_destroy(peer.subcompositor);
	wl_registry_destroy(registry);
	tx_pump(&peer);
	wl_display_disconnect(peer.conn);
	tx_pump(tx);
	for (int i = 0; i < FRAMES; i++) {
		wlr_buffer_drop(&buffers[i]);
	}
}

// Every frame takes longer to finish than the limits let it wait: its fence
// signals LATENCY frames after its commit, and the client commits a new frame
// each step. The frame that has waited longest finishes first, so it must be
// kept while newer frames are dropped behind it, or nothing is ever shown.
// With a fence on the child in every `child_fence_period`th frame, the
// surfaces reach their limits at different times.
static void test_sustained_stall_shows_frames(struct tx *tx, bool with_child,
		int child_fence_period) {
	struct tx peer = { .server = tx->server, .loop = tx->loop };
	int pair[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
	peer.client = wl_client_create(tx->server, pair[0]);
	peer.conn = wl_display_connect_to_fd(pair[1]);
	assert(peer.client && peer.conn);
	struct wl_registry *registry = wl_display_get_registry(peer.conn);
	wl_registry_add_listener(registry, &tx_registry_listener, &peer);
	tx_pump(&peer);

	size_t index = tx->n_surfaces;
	struct wl_surface *parent = wl_compositor_create_surface(peer.compositor);
	struct wl_surface *child = wl_compositor_create_surface(peer.compositor);
	struct wl_subsurface *sub = NULL;
	if (with_child) {
		sub = wl_subcompositor_get_subsurface(peer.subcompositor, child, parent);
	}
	tx_pump(&peer);
	struct wlr_surface *p = tx->surfaces[index], *c = tx->surfaces[index + 1];

	enum {
		LATENCY = COMMIT_DEFERRAL_MAX_OUTSTANDING + 4,
		FRAMES = 10 * COMMIT_DEFERRAL_MAX_OUTSTANDING,
	};
	struct wlr_buffer buffers[FRAMES];
	int fences[FRAMES][2], child_fences[FRAMES][2];
	struct tx_defer_hook hook, child_hook;
	tx_defer_hook_init(&hook, p);
	tx_defer_hook_init(&child_hook, c);
	struct hook_release release, child_release;
	hook_release_init(&release, &hook);
	hook_release_init(&child_release, &child_hook);
	int shown_during_stall = 0, last_shown = -1;
	for (int i = 0; i < FRAMES; i++) {
		int size = 100 + i;
		wlr_buffer_init(&buffers[i], &fake_buffer_impl, size, size);
		assert(pipe(fences[i]) == 0 && pipe(child_fences[i]) == 0);
		if (with_child) {
			if (child_fence_period > 0 && i % child_fence_period == 0) {
				child_hook.fence_fd = child_fences[i][0];
			}
			fake_attach_pending(c, &buffers[i], size, size);
			wl_surface_commit(child);
		}
		hook.fence_fd = fences[i][0];
		fake_attach_pending(p, &buffers[i], size, size);
		wl_surface_commit(parent);
		tx_pump(&peer);
		if (i >= LATENCY) {
			// A dropped frame's waiter has already closed its read end.
			(void)!write(fences[i - LATENCY][1], "x", 1);
			(void)!write(child_fences[i - LATENCY][1], "x", 1);
			tx_pump(&peer);
		}
		assert(wl_display_get_error(peer.conn) == 0);
		assert(!with_child || p->current.width == c->current.width);
		int shown = p->current.width - 100;
		if (shown != last_shown && shown >= 0) {
			shown_during_stall++;
			last_shown = shown;
		}
		// What is on screen is never more than two latencies old.
		assert(i < 2 * LATENCY || shown >= i - 2 * LATENCY);
	}
	printf("sustained stall (child %d, child fence period %d): %d of %d frames shown "
		"during the stall, last %d\n", with_child, child_fence_period, shown_during_stall,
		FRAMES, last_shown);
	assert(shown_during_stall >= FRAMES / (2 * LATENCY));

	for (int i = FRAMES - LATENCY; i < FRAMES; i++) {
		(void)!write(fences[i][1], "x", 1);
		(void)!write(child_fences[i][1], "x", 1);
		tx_pump(&peer);
	}
	assert(p->current.width == 100 + FRAMES - 1);

	wl_list_remove(&hook.client_commit.link);
	wl_list_remove(&child_hook.client_commit.link);
	wl_list_remove(&release.destroy.link);
	wl_list_remove(&child_release.destroy.link);
	for (int i = 0; i < FRAMES; i++) {
		close(fences[i][1]);
		close(child_fences[i][1]);
		if (child_fence_period == 0 || i % child_fence_period != 0) {
			close(child_fences[i][0]);
		}
	}
	if (sub != NULL) {
		wl_subsurface_destroy(sub);
	}
	wl_surface_destroy(child);
	wl_surface_destroy(parent);
	wl_compositor_destroy(peer.compositor);
	wl_subcompositor_destroy(peer.subcompositor);
	wl_registry_destroy(registry);
	tx_pump(&peer);
	wl_display_disconnect(peer.conn);
	tx_pump(tx);
	for (int i = 0; i < FRAMES; i++) {
		wlr_buffer_drop(&buffers[i]);
	}
}

// A client that attaches one buffer to several queued frames holds one
// buffer. Seven such frames stay within the limit on waits per surface, and
// their buffer must be charged to the client once, or the byte limit would
// discard frames that cost nothing to keep.
static void test_shared_buffer_bytes(struct tx *tx) {
	struct tx peer = { .server = tx->server, .loop = tx->loop };
	int pair[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
	peer.client = wl_client_create(tx->server, pair[0]);
	peer.conn = wl_display_connect_to_fd(pair[1]);
	assert(peer.client && peer.conn);
	struct wl_registry *registry = wl_display_get_registry(peer.conn);
	wl_registry_add_listener(registry, &tx_registry_listener, &peer);
	tx_pump(&peer);

	size_t index = tx->n_surfaces;
	struct wl_surface *surface = wl_compositor_create_surface(peer.compositor);
	tx_pump(&peer);
	struct wlr_surface *s = tx->surfaces[index];

	enum { FRAMES = COMMIT_DEFERRAL_MAX_OUTSTANDING - 1, SIZE = 3300 };
	struct wlr_buffer buffer;
	wlr_buffer_init(&buffer, &fake_buffer_impl, SIZE, SIZE);
	assert(FRAMES * commit_deferral_buffer_bytes(&buffer) > COMMIT_DEFERRAL_MAX_CLIENT_BYTES);
	int fences[FRAMES][2];
	struct tx_defer_hook hook;
	tx_defer_hook_init(&hook, s);
	for (int i = 0; i < FRAMES; i++) {
		assert(pipe(fences[i]) == 0);
		hook.fence_fd = fences[i][0];
		fake_attach_pending(s, &buffer, SIZE, SIZE);
		wl_surface_commit(surface);
		tx_pump(&peer);
	}
	int kept = 0;
	struct wlr_surface_state *state;
	wl_list_for_each(state, &s->cached, cached_state_link) {
		kept += state->buffer == &buffer;
	}
	printf("shared buffer bytes: %d of %d queued frames kept their buffer\n", kept, FRAMES);
	assert(kept == FRAMES);
	for (int i = 0; i < FRAMES; i++) {
		assert(write(fences[i][1], "x", 1) == 1);
		tx_pump(&peer);
	}
	assert(s->current.width == SIZE && wl_list_empty(&s->cached));

	wl_list_remove(&hook.client_commit.link);
	for (int i = 0; i < FRAMES; i++) {
		close(fences[i][1]);
	}
	wl_surface_destroy(surface);
	wl_compositor_destroy(peer.compositor);
	wl_subcompositor_destroy(peer.subcompositor);
	wl_registry_destroy(registry);
	tx_pump(&peer);
	wl_display_disconnect(peer.conn);
	tx_pump(tx);
	wlr_buffer_drop(&buffer);
}

// A dropped update shows nothing, so the frame it applies behind is still the
// one on screen when the output is next presented. That frame's feedback
// must survive the dropped update, and the dropped update's must not.
static void test_dropped_update_keeps_feedback(struct tx *tx) {
	struct tx peer = { .server = tx->server, .loop = tx->loop };
	int pair[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
	peer.client = wl_client_create(tx->server, pair[0]);
	peer.conn = wl_display_connect_to_fd(pair[1]);
	assert(peer.client && peer.conn);
	struct wl_registry *registry = wl_display_get_registry(peer.conn);
	wl_registry_add_listener(registry, &tx_registry_listener, &peer);
	tx_pump(&peer);
	assert(peer.presentation_name != 0);
	struct wp_presentation *presentation = wl_registry_bind(registry,
		peer.presentation_name, &wp_presentation_interface, 1);

	size_t index = tx->n_surfaces;
	struct wl_surface *surface = wl_compositor_create_surface(peer.compositor);
	tx_pump(&peer);
	struct wlr_surface *s = tx->surfaces[index];

	// One more wait than the surface may hold: the second frame is dropped
	// while it is queued behind the first.
	enum { FRAMES = COMMIT_DEFERRAL_MAX_OUTSTANDING + 1 };
	struct wlr_buffer buffers[FRAMES];
	int fences[FRAMES][2];
	bool discarded[FRAMES] = {0};
	struct tx_defer_hook hook;
	tx_defer_hook_init(&hook, s);
	for (int i = 0; i < FRAMES; i++) {
		int size = 100 + i;
		wlr_buffer_init(&buffers[i], &fake_buffer_impl, size, size);
		assert(pipe(fences[i]) == 0);
		hook.fence_fd = fences[i][0];
		wp_presentation_feedback_add_listener(
			wp_presentation_feedback(presentation, surface), &feedback_listener, &discarded[i]);
		fake_attach_pending(s, &buffers[i], size, size);
		wl_surface_commit(surface);
		tx_pump(&peer);
	}
	assert(s->current.width == 0 && !discarded[0]);

	assert(write(fences[0][1], "x", 1) == 1);
	tx_pump(&peer);
	printf("dropped update keeps feedback: showing %d (want 100), first frame's "
		"feedback discarded %d (want 0), dropped frame's %d (want 1)\n",
		s->current.width, discarded[0], discarded[1]);
	assert(s->current.width == 100);
	assert(s->current.committed & WLR_SURFACE_STATE_BUFFER_DISCARDED);
	assert(discarded[1] && !discarded[0]);

	for (int i = 1; i < FRAMES; i++) {
		// The dropped frame's waiter has already closed its read end.
		(void)!write(fences[i][1], "x", 1);
		tx_pump(&peer);
	}
	assert(s->current.width == 100 + FRAMES - 1);

	wl_list_remove(&hook.client_commit.link);
	for (int i = 0; i < FRAMES; i++) {
		close(fences[i][1]);
	}
	wl_surface_destroy(surface);
	wp_presentation_destroy(presentation);
	wl_compositor_destroy(peer.compositor);
	wl_subcompositor_destroy(peer.subcompositor);
	wl_registry_destroy(registry);
	tx_pump(&peer);
	wl_display_disconnect(peer.conn);
	tx_pump(tx);
	for (int i = 0; i < FRAMES; i++) {
		wlr_buffer_drop(&buffers[i]);
	}
}

static void handle_xdg_configure(void *data, struct xdg_surface *surface, uint32_t serial) {
	xdg_surface_ack_configure(surface, serial);
}

static const struct xdg_surface_listener xdg_listener = {
	.configure = handle_xdg_configure,
};

struct frame_watch {
	struct wl_callback *first;
	size_t count;
};

static void handle_frame_done(void *data, struct wl_callback *callback, uint32_t time) {
	struct frame_watch *watch = data;
	if (watch->count == 0) {
		assert(callback == watch->first);
	}
	watch->count++;
	wl_callback_destroy(callback);
}

static const struct wl_callback_listener frame_listener = {
	.done = handle_frame_done,
};

static void test_discarded_xdg_surface(struct tx *tx, struct wl_registry *registry) {
	assert(wlr_xdg_shell_create(tx->server, 1));
	tx_pump(tx);
	struct xdg_wm_base *wm = wl_registry_bind(registry, tx->xdg_shell_name,
		&xdg_wm_base_interface, 1);
	size_t index = tx->n_surfaces;
	struct wl_surface *surface = wl_compositor_create_surface(tx->compositor);
	struct xdg_surface *xdg = xdg_wm_base_get_xdg_surface(wm, surface);
	xdg_surface_add_listener(xdg, &xdg_listener, NULL);
	struct xdg_toplevel *toplevel = xdg_surface_get_toplevel(xdg);
	wl_surface_commit(surface);
	tx_pump(tx);
	struct wlr_surface *server = tx->surfaces[index];
	struct wlr_xdg_surface *shell_surface = wlr_xdg_surface_try_from_wlr_surface(server);
	assert(shell_surface);
	wlr_xdg_surface_schedule_configure(shell_surface);
	tx_pump(tx);

	struct tx_defer_hook hook;
	tx_defer_hook_init(&hook, server);
	struct wlr_buffer small, large;
	wlr_buffer_init(&small, &fake_buffer_impl, 40, 40);
	wlr_buffer_init(&large, &fake_buffer_impl, 80, 80);

	// No output can deliver a callback until this toplevel first maps.
	struct frame_watch frames = {0};
	for (size_t attempt = 1; attempt <= 2; attempt++) {
		int64_t start = now_ms();
		fake_attach_pending(server, &small, 40, 40);
		if (attempt == 1) {
			commit_with_failed_fence(tx, surface, &hook);
			frames.first = wl_surface_frame(surface);
			wl_callback_add_listener(frames.first, &frame_listener, &frames);
			wl_surface_commit(surface);
			// Each CU's callbacks must be delivered in commit order.
			wl_callback_add_listener(wl_surface_frame(surface), &frame_listener, &frames);
			wl_surface_commit(surface);
			tx_pump(tx);
		} else {
			wl_callback_add_listener(wl_surface_frame(surface), &frame_listener, &frames);
			commit_with_failed_fence(tx, surface, &hook);
		}
		while (frames.count < attempt + 1 && now_ms() - start < 2000) {
			wl_event_loop_dispatch(tx->loop, 10);
			tx_pump(tx);
		}
		assert(frames.count == attempt + 1 && !server->mapped);
		assert(now_ms() - start >= 20);
	}

	// A callback alone must not keep an otherwise idle, unmapped client running.
	wl_callback_add_listener(wl_surface_frame(surface), &frame_listener, &frames);
	wl_surface_commit(surface);
	tx_pump(tx);
	pump(tx->loop, 150);
	tx_pump(tx);
	assert(frames.count == 3);

	xdg_surface_set_window_geometry(xdg, 0, 0, 70, 70);
	fake_attach_pending(server, &small, 40, 40);
	wl_surface_commit(surface);
	tx_pump(tx);
	assert(server->mapped && shell_surface->geometry.width == 40);
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_surface_send_frame_done(server, &now);
	tx_pump(tx);
	assert(frames.count == 4);

	xdg_surface_set_window_geometry(xdg, 0, 0, 75, 75);
	fake_attach_pending(server, &large, 80, 80);
	commit_with_failed_fence(tx, surface, &hook);
	assert(shell_surface->geometry.width == 40);
	// The client may omit set_window_geometry on its redraw.
	fake_attach_pending(server, &large, 80, 80);
	wl_surface_commit(surface);
	tx_pump(tx);
	assert(shell_surface->geometry.width == 75);

	// A later discard without a new geometry must preserve the old clamp.
	fake_attach_pending(server, &small, 40, 40);
	commit_with_failed_fence(tx, surface, &hook);
	fake_attach_pending(server, &small, 40, 40);
	wl_surface_commit(surface);
	tx_pump(tx);
	assert(shell_surface->geometry.width == 75);

	// The clamp belongs to the size and subsurface bounds of the CU that
	// carried set_window_geometry, even if the next buffer has another size.
	size_t child_index = tx->n_surfaces;
	struct wl_surface *child = wl_compositor_create_surface(tx->compositor);
	struct wl_subsurface *sub = wl_subcompositor_get_subsurface(tx->subcompositor, child, surface);
	wl_subsurface_set_position(sub, -12, 5);
	tx_pump(tx);
	fake_attach_pending(tx->surfaces[child_index], &small, 40, 40);
	wl_surface_commit(child);
	wl_surface_commit(surface);
	tx_pump(tx);
	assert(tx->surfaces[child_index]->mapped);
	xdg_surface_set_window_geometry(xdg, -20, 10, 140, 140);
	fake_attach_pending(server, &large, 80, 80);
	commit_with_failed_fence(tx, surface, &hook);
	assert(shell_surface->geometry.width == 75);
	wl_subsurface_set_position(sub, -25, 5);
	fake_attach_pending(server, &small, 40, 40);
	wl_surface_commit(surface);
	tx_pump(tx);
	struct wlr_box expected = { .x = -12, .y = 10, .width = 92, .height = 70 };
	assert(wlr_box_equal(&shell_surface->geometry, &expected));
	wl_subsurface_destroy(sub);
	wl_surface_destroy(child);
	wl_list_remove(&hook.client_commit.link);
	wlr_buffer_drop(&small);
	wlr_buffer_drop(&large);
	xdg_toplevel_destroy(toplevel);
	xdg_surface_destroy(xdg);
	wl_surface_destroy(surface);
	xdg_wm_base_destroy(wm);
	tx_pump(tx);
}

// The compositor half of a layer surface: configure it on its initial commit
// and whenever it asks for another size.
struct layer_server {
	struct wl_listener new_surface, commit, destroy;
	struct wlr_layer_surface_v1 *surface;
};

static void handle_layer_commit(struct wl_listener *listener, void *data) {
	struct layer_server *server = wl_container_of(listener, server, commit);
	struct wlr_layer_surface_v1 *surface = server->surface;
	if (surface->initialized && (surface->initial_commit ||
			(surface->current.committed & WLR_LAYER_SURFACE_V1_STATE_DESIRED_SIZE))) {
		wlr_layer_surface_v1_configure(surface, surface->current.desired_width,
			surface->current.desired_height);
	}
}

static void handle_layer_destroy(struct wl_listener *listener, void *data) {
	struct layer_server *server = wl_container_of(listener, server, destroy);
	wl_list_remove(&server->commit.link);
	wl_list_remove(&server->destroy.link);
}

static void handle_new_layer_surface(struct wl_listener *listener, void *data) {
	struct layer_server *server = wl_container_of(listener, server, new_surface);
	server->surface = data;
	server->commit.notify = handle_layer_commit;
	wl_signal_add(&server->surface->surface->events.commit, &server->commit);
	server->destroy.notify = handle_layer_destroy;
	wl_signal_add(&server->surface->surface->events.destroy, &server->destroy);
}

// The client half: after hiding, drop configures without an ack until the
// reply to a wl_display.sync shows that the compositor processed the unmap.
struct layer_client {
	bool hiding;
	size_t acked, ignored;
};

static void handle_layer_configure(void *data, struct zwlr_layer_surface_v1 *surface,
		uint32_t serial, uint32_t width, uint32_t height) {
	struct layer_client *client = data;
	if (client->hiding) {
		client->ignored++;
		return;
	}
	client->acked++;
	zwlr_layer_surface_v1_ack_configure(surface, serial);
}

static void handle_layer_closed(void *data, struct zwlr_layer_surface_v1 *surface) {
	// Never closed by this compositor.
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
	.configure = handle_layer_configure,
	.closed = handle_layer_closed,
};

static void handle_hide_done(void *data, struct wl_callback *callback, uint32_t serial) {
	struct layer_client *client = data;
	client->hiding = false;
	wl_callback_destroy(callback);
}

static const struct wl_callback_listener hide_listener = {
	.done = handle_hide_done,
};

// A hide must be complete by the time the client can observe that it was
// processed, even if frames before it still wait on their fences. Otherwise a
// resize between them is configured after that point and then forgotten by
// the unmap, and the ack for it is a fatal error.
static void test_unmap_behind_deferred_frames(struct tx *tx, struct wl_registry *registry) {
	struct wlr_layer_shell_v1 *shell = wlr_layer_shell_v1_create(tx->server, 4);
	assert(shell);
	struct layer_server layer = { .new_surface.notify = handle_new_layer_surface };
	wl_signal_add(&shell->events.new_surface, &layer.new_surface);
	tx_pump(tx);
	struct zwlr_layer_shell_v1 *manager = wl_registry_bind(registry, tx->layer_shell_name,
		&zwlr_layer_shell_v1_interface, 4);

	struct wlr_buffer buffer;
	wlr_buffer_init(&buffer, &fake_buffer_impl, 40, 40);

	// Hide a surface on display, then one whose first frames still wait.
	for (int mapped = 1; mapped >= 0; mapped--) {
		size_t index = tx->n_surfaces;
		struct wl_surface *surface = wl_compositor_create_surface(tx->compositor);
		struct zwlr_layer_surface_v1 *layer_surface = zwlr_layer_shell_v1_get_layer_surface(
			manager, surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "test");
		struct layer_client client = {0};
		zwlr_layer_surface_v1_add_listener(layer_surface, &layer_listener, &client);
		zwlr_layer_surface_v1_set_size(layer_surface, 40, 40);
		wl_surface_commit(surface);
		tx_pump(tx);
		struct wlr_surface *server = tx->surfaces[index];
		assert(client.acked == 1 && layer.surface->configured);
		if (mapped) {
			fake_attach_pending(server, &buffer, 40, 40);
			wl_surface_commit(surface);
			tx_pump(tx);
		}
		assert(server->mapped == mapped);

		struct tx_defer_hook hook;
		tx_defer_hook_init(&hook, server);
		struct hook_release release;
		hook_release_init(&release, &hook);
		int fences[2][2];
		for (int i = 0; i < 2; i++) {
			assert(pipe(fences[i]) == 0);
			hook.fence_fd = fences[i][0];
			fake_attach_pending(server, &buffer, 40, 40);
			wl_surface_commit(surface);
			tx_pump(tx);
		}
		assert(server->mapped == mapped && !wl_list_empty(&server->cached));

		zwlr_layer_surface_v1_set_size(layer_surface, 60, 60);
		wl_surface_commit(surface);
		wl_surface_attach(surface, NULL, 0, 0);
		wl_surface_commit(surface);
		client.hiding = true;
		wl_callback_add_listener(wl_display_sync(tx->conn), &hide_listener, &client);
		tx_pump(tx);
		printf("unmap behind deferred frames (mapped %d): hiding %d, still cached %d, "
			"configures ignored %zu, acked %zu\n", mapped, client.hiding,
			!wl_list_empty(&server->cached), client.ignored, client.acked);
		for (int i = 0; i < 2; i++) {
			(void)!write(fences[i][1], "x", 1);
			tx_pump(tx);
			close(fences[i][1]);
		}
		assert(!client.hiding && client.ignored == 1 && client.acked == 1);
		assert(!server->mapped && wl_list_empty(&server->cached));
		assert(!fd_is_open(fences[0][0]) && !fd_is_open(fences[1][0]));
		assert(!layer.surface->initialized && !layer.surface->configured);

		// The next show starts over with an initial commit.
		wl_surface_commit(surface);
		tx_pump(tx);
		assert(client.acked == 2 && layer.surface->configured);
		fake_attach_pending(server, &buffer, 60, 60);
		wl_surface_commit(surface);
		tx_pump(tx);
		assert(server->mapped);

		zwlr_layer_surface_v1_destroy(layer_surface);
		wl_surface_destroy(surface);
		tx_pump(tx);
	}

	wl_list_remove(&layer.new_surface.link);
	zwlr_layer_shell_v1_destroy(manager);
	tx_pump(tx);
	wlr_buffer_drop(&buffer);
}

// The child's update must be there when the parent is shown again, so a hide
// cannot drop it. It waits for the child's fence, or applies the update if
// only the parent's frame is still waiting.
static void test_unmap_keeps_child_update(struct tx *tx, bool fence_parent, bool fence_child) {
	size_t index = tx->n_surfaces;
	struct wl_surface *parent = wl_compositor_create_surface(tx->compositor);
	struct wl_surface *child = wl_compositor_create_surface(tx->compositor);
	struct wl_subsurface *sub = wl_subcompositor_get_subsurface(tx->subcompositor, child, parent);
	tx_pump(tx);
	struct wlr_surface *p = tx->surfaces[index], *c = tx->surfaces[index + 1];
	struct wlr_buffer small, large;
	wlr_buffer_init(&small, &fake_buffer_impl, 40, 40);
	wlr_buffer_init(&large, &fake_buffer_impl, 80, 80);
	fake_attach_pending(c, &small, 40, 40);
	wl_surface_commit(child);
	fake_attach_pending(p, &small, 40, 40);
	wl_surface_commit(parent);
	tx_pump(tx);
	assert(c->current.width == 40 && wlr_surface_has_buffer(p));

	struct wlr_surface *fenced[2];
	size_t n = 0;
	if (fence_parent) {
		fenced[n++] = p;
	}
	if (fence_child) {
		fenced[n++] = c;
	}
	struct tx_defer_hook hooks[2];
	int fences[2][2];
	for (size_t i = 0; i < n; i++) {
		tx_defer_hook_init(&hooks[i], fenced[i]);
		assert(pipe(fences[i]) == 0);
		hooks[i].fence_fd = fences[i][0];
	}
	fake_attach_pending(c, &large, 80, 80);
	wl_surface_commit(child);
	fake_attach_pending(p, &large, 80, 80);
	wl_surface_commit(parent);
	wl_surface_attach(parent, NULL, 0, 0);
	wl_surface_commit(parent);
	tx_pump(tx);
	assert(wlr_surface_has_buffer(p) == fence_child);
	assert(c->current.width == (fence_child ? 40 : 80));
	for (size_t i = 0; i < n; i++) {
		// Either the hide is complete or every frame before it still waits.
		assert(fd_is_open(fences[i][0]) == fence_child);
	}

	for (size_t i = 0; i < n; i++) {
		(void)!write(fences[i][1], "x", 1);
		tx_pump(tx);
		close(fences[i][1]);
		wl_list_remove(&hooks[i].client_commit.link);
	}
	assert(!wlr_surface_has_buffer(p) && wl_list_empty(&p->cached));
	assert(c->current.width == 80 && wl_list_empty(&c->cached));

	wl_subsurface_destroy(sub);
	wl_surface_destroy(child);
	wl_surface_destroy(parent);
	tx_pump(tx);
	wlr_buffer_drop(&small);
	wlr_buffer_drop(&large);
}

// Without memory to retain the dropped buffers, the hide waits its turn.
static void test_unmap_no_memory(struct tx *tx) {
	size_t index = tx->n_surfaces;
	struct wl_surface *surface = wl_compositor_create_surface(tx->compositor);
	tx_pump(tx);
	struct wlr_surface *server = tx->surfaces[index];
	struct wlr_buffer buffer;
	wlr_buffer_init(&buffer, &fake_buffer_impl, 40, 40);
	struct tx_defer_hook hook;
	tx_defer_hook_init(&hook, server);
	int fences[2][2];
	for (int i = 0; i < 2; i++) {
		assert(pipe(fences[i]) == 0);
		hook.fence_fd = fences[i][0];
		fake_attach_pending(server, &buffer, 40, 40);
		wl_surface_commit(surface);
		tx_pump(tx);
	}
	fail_discard_reservation = true;
	wl_surface_attach(surface, NULL, 0, 0);
	wl_surface_commit(surface);
	tx_pump(tx);
	assert(!fail_discard_reservation && !wl_list_empty(&server->cached));
	for (int i = 0; i < 2; i++) {
		assert(fd_is_open(fences[i][0]));
		assert(write(fences[i][1], "x", 1) == 1);
		tx_pump(tx);
		close(fences[i][1]);
	}
	assert(!wlr_surface_has_buffer(server) && wl_list_empty(&server->cached));
	wl_list_remove(&hook.client_commit.link);
	wl_surface_destroy(surface);
	tx_pump(tx);
	wlr_buffer_drop(&buffer);
}

static void handle_lock_configure(void *data, struct ext_session_lock_surface_v1 *surface,
		uint32_t serial, uint32_t width, uint32_t height) {
	ext_session_lock_surface_v1_ack_configure(surface, serial);
}

static const struct ext_session_lock_surface_v1_listener lock_listener = {
	.configure = handle_lock_configure,
};

struct lock_map_watch {
	struct wl_listener map;
	struct wlr_surface *surface;
	size_t count;
};

static void handle_lock_map(struct wl_listener *listener, void *data) {
	struct lock_map_watch *watch = wl_container_of(listener, watch, map);
	assert(wlr_surface_has_buffer(watch->surface));
	watch->count++;
}

static void test_session_lock_map(struct tx *tx, struct wl_registry *registry) {
	struct wlr_backend *backend = wlr_headless_backend_create(tx->loop);
	assert(backend);
	struct wlr_output *output = wlr_headless_add_output(backend, 80, 80);
	assert(output);
	wlr_output_create_global(output, tx->server);
	assert(wlr_session_lock_manager_v1_create(tx->server));
	tx_pump(tx);
	struct wl_output *client_output = wl_registry_bind(registry, tx->output_name, &wl_output_interface, 3);
	struct ext_session_lock_manager_v1 *manager = wl_registry_bind(registry, tx->lock_manager_name,
		&ext_session_lock_manager_v1_interface, 1);
	struct ext_session_lock_v1 *lock = ext_session_lock_manager_v1_lock(manager);
	size_t index = tx->n_surfaces;
	struct wl_surface *surface = wl_compositor_create_surface(tx->compositor);
	struct ext_session_lock_surface_v1 *lock_surface =
		ext_session_lock_v1_get_lock_surface(lock, surface, client_output);
	ext_session_lock_surface_v1_add_listener(lock_surface, &lock_listener, NULL);
	tx_pump(tx);
	struct wlr_surface *server = tx->surfaces[index];
	struct wlr_session_lock_surface_v1 *server_lock_surface =
		wlr_session_lock_surface_v1_try_from_wlr_surface(server);
	assert(server_lock_surface);
	wlr_session_lock_surface_v1_configure(server_lock_surface, 80, 80);
	tx_pump(tx);
	assert(server_lock_surface->configured);

	struct lock_map_watch watch = { .map.notify = handle_lock_map, .surface = server };
	wl_signal_add(&server->events.map, &watch.map);
	struct tx_defer_hook hook;
	tx_defer_hook_init(&hook, server);
	struct wlr_buffer buffer;
	wlr_buffer_init(&buffer, &fake_buffer_impl, 80, 80);
	fake_attach_pending(server, &buffer, 80, 80);
	commit_with_failed_fence(tx, surface, &hook);
	assert(server->current.committed & WLR_SURFACE_STATE_BUFFER_DISCARDED);
	assert(server_lock_surface->configured && !server->mapped && watch.count == 0);

	int fence[2];
	assert(pipe(fence) == 0);
	hook.fence_fd = fence[0];
	fake_attach_pending(server, &buffer, 80, 80);
	wl_surface_commit(surface);
	tx_pump(tx);
	assert(!server->mapped && watch.count == 0);
	assert(write(fence[1], "x", 1) == 1);
	tx_pump(tx);
	close(fence[1]);
	assert(server->mapped && watch.count == 1);
	// A later discard keeps the already mapped, correctly sized lock image.
	fake_attach_pending(server, &buffer, 80, 80);
	commit_with_failed_fence(tx, surface, &hook);
	assert(server->mapped && watch.count == 1 && server->current.width == 80);

	wl_list_remove(&watch.map.link);
	wl_list_remove(&hook.client_commit.link);
	wlr_buffer_drop(&buffer);
	struct wl_resource *lock_resource = wl_client_get_object(tx->client, wl_proxy_get_id((struct wl_proxy *)lock));
	wlr_session_lock_v1_destroy(wl_resource_get_user_data(lock_resource));
	ext_session_lock_surface_v1_destroy(lock_surface);
	ext_session_lock_v1_destroy(lock);
	ext_session_lock_manager_v1_destroy(manager);
	wl_surface_destroy(surface);
	wl_output_release(client_output);
	tx_pump(tx);
	wlr_backend_destroy(backend);
}

static void test_discarded_cursor_offset(struct tx *tx) {
	size_t i = tx->n_surfaces;
	struct wl_surface *surface = wl_compositor_create_surface(tx->compositor);
	tx_pump(tx);
	struct wlr_surface *server = tx->surfaces[i];
	struct wlr_cursor *cursor = wlr_cursor_create();
	assert(cursor);
	wlr_cursor_set_surface(cursor, server, 16, 16);
	struct wlr_buffer buffer;
	wlr_buffer_init(&buffer, &fake_buffer_impl, 32, 32);
	fake_attach_pending(server, &buffer, 32, 32);
	wl_surface_commit(surface);
	tx_pump(tx);

	struct tx_defer_hook hook;
	tx_defer_hook_init(&hook, server);
	wl_surface_offset(surface, 5, 3);
	fake_attach_pending(server, &buffer, 32, 32);
	commit_with_failed_fence(tx, surface, &hook);
	assert(cursor->surface_hotspot.x == 11 && cursor->surface_hotspot.y == 13);

	// An absolute hotspot change after the discard supersedes its delta.
	wlr_cursor_set_surface(cursor, server, 8, 8);
	wl_surface_offset(surface, -2, 1);
	wl_surface_commit(surface);
	tx_pump(tx);
	fake_attach_pending(server, &buffer, 32, 32);
	wl_surface_commit(surface);
	tx_pump(tx);
	assert(cursor->surface_hotspot.x == 10 && cursor->surface_hotspot.y == 7);

	wlr_cursor_destroy(cursor);
	wlr_buffer_drop(&buffer);
	wl_list_remove(&hook.client_commit.link);
	wl_surface_destroy(surface);
	tx_pump(tx);
}

static void test_cached_color_surface_destroy(struct tx *tx, struct wl_registry *registry) {
	const enum wp_color_manager_v1_primaries primaries = WP_COLOR_MANAGER_V1_PRIMARIES_BT2020;
	const enum wp_color_manager_v1_transfer_function tf = WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ;
	const enum wp_color_manager_v1_render_intent intent = WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL;
	assert(wlr_color_manager_v1_create(tx->server, 1, &(struct wlr_color_manager_v1_options){
		.features = { .parametric = true },
		.primaries = &primaries, .primaries_len = 1,
		.transfer_functions = &tf, .transfer_functions_len = 1,
		.render_intents = &intent, .render_intents_len = 1,
	}));
	tx_pump(tx);
	struct wp_color_manager_v1 *colors = wl_registry_bind(registry,
		tx->color_manager_name, &wp_color_manager_v1_interface, 1);
	struct wp_color_representation_manager_v1 *representations = wl_registry_bind(registry,
		tx->color_repr_name, &wp_color_representation_manager_v1_interface, 1);
	struct wp_image_description_creator_params_v1 *params = wp_color_manager_v1_create_parametric_creator(colors);
	wp_image_description_creator_params_v1_set_primaries_named(params, primaries);
	wp_image_description_creator_params_v1_set_tf_named(params, tf);
	struct wp_image_description_v1 *image = wp_image_description_creator_params_v1_create(params);
	size_t index = tx->n_surfaces;
	struct wl_surface *surface = wl_compositor_create_surface(tx->compositor);
	struct wp_color_management_surface_v1 *color = wp_color_manager_v1_get_surface(colors, surface);
	struct wp_color_representation_surface_v1 *repr =
		wp_color_representation_manager_v1_get_surface(representations, surface);
	tx_pump(tx);
	struct wlr_surface *server = tx->surfaces[index];
	uint32_t first = wlr_surface_lock_pending(server);
	wp_color_management_surface_v1_set_image_description(color, image, intent);
	wp_color_representation_surface_v1_set_coefficients_and_range(repr,
		WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT709,
		WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_LIMITED);
	wl_surface_commit(surface);
	wp_color_management_surface_v1_destroy(color);
	wp_color_representation_surface_v1_destroy(repr);
	tx_pump(tx);

	uint32_t reset = wlr_surface_lock_pending(server);
	wl_surface_commit(surface);
	color = wp_color_manager_v1_get_surface(colors, surface);
	repr = wp_color_representation_manager_v1_get_surface(representations, surface);
	wp_color_management_surface_v1_set_image_description(color, image, intent);
	wp_color_representation_surface_v1_set_chroma_location(repr,
		WP_COLOR_REPRESENTATION_SURFACE_V1_CHROMA_LOCATION_TYPE_2);
	tx_pump(tx);
	uint32_t rebound = wlr_surface_lock_pending(server);
	wl_surface_commit(surface);
	tx_pump(tx);

	wlr_surface_unlock_cached(server, first);
	const struct wlr_image_description_v1_data *description = wlr_surface_get_image_description_v1_data(server);
	assert(description && description->primaries_named == primaries && description->tf_named == tf);
	assert(wlr_color_representation_v1_get_surface_state(server)->coefficients ==
		WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT709);
	wlr_surface_unlock_cached(server, reset);
	assert(wlr_surface_get_image_description_v1_data(server) == NULL);
	assert(wlr_color_representation_v1_get_surface_state(server)->coefficients == 0);
	wlr_surface_unlock_cached(server, rebound);
	assert(wlr_surface_get_image_description_v1_data(server) != NULL);
	assert(wlr_color_representation_v1_get_surface_state(server)->chroma_location ==
		WP_COLOR_REPRESENTATION_SURFACE_V1_CHROMA_LOCATION_TYPE_2);

	wl_surface_destroy(surface);
	wp_color_management_surface_v1_destroy(color);
	wp_color_representation_surface_v1_destroy(repr);
	wp_image_description_v1_destroy(image);
	wp_color_representation_manager_v1_destroy(representations);
	wp_color_manager_v1_destroy(colors);
	tx_pump(tx);
}

// --- §48: surface teardown ordering ------------------------------------------

static int teardown_order_counter;
static int teardown_destroy_signal_order;
static int teardown_addon_order;
static bool teardown_addon_saw_cached;
static struct wlr_surface *teardown_watch_surface;

static void handle_teardown_destroy(struct wl_listener *listener, void *data) {
	teardown_destroy_signal_order = ++teardown_order_counter;
	// surface_handle_resource_destroy() asserts the signal has no listeners
	// left; removal from inside wl_signal_emit_mutable() is supported.
	wl_list_remove(&listener->link);
	wl_list_init(&listener->link);
}

static void teardown_addon_destroy(struct wlr_addon *addon) {
	teardown_addon_order = ++teardown_order_counter;
	teardown_addon_saw_cached =
		!wl_list_empty(&teardown_watch_surface->cached);
	wlr_addon_finish(addon);
}

static const struct wlr_addon_interface teardown_addon_impl = {
	.name = "test_teardown_order",
	.destroy = teardown_addon_destroy,
};

// --- §31: destroy the wl_subsurface ROLE from inside an applying unlock ------
//
// subsurface_release_all_cycles() performs several applying unlocks in a row,
// and each one runs compositor commit listeners that may destroy the object the
// loop is walking. The guard that existed for this watched
// surface->events.destroy only — but wl_subsurface.destroy takes the role away
// while the wlr_surface lives on, so the guard never fires and the caller goes
// on to use freed memory. This listener reproduces that precisely.
static struct wlr_subsurface *uaf_target;
static int uaf_fired;

static void uaf_handle_commit(struct wl_listener *listener, void *data) {
	if (uaf_target == NULL || uaf_fired++ != 0) {
		return;
	}
	struct wl_resource *resource = uaf_target->resource;
	uaf_target = NULL;
	// Takes the role, not the surface: subsurface_role_destroy() ->
	// subsurface_destroy() -> free(), with the wlr_surface still alive.
	wl_resource_destroy(resource);
}

// --- disabled mode -----------------------------------------------------------
//
// WLR_COMMIT_FENCE_DEFERRAL=0 promises upstream behaviour, and the value is read
// once per process, so this cannot be checked from inside the enabled-mode run.
// meson runs the same binary a second time with the variable set and lands here.
//
// The interesting assertion is the one that looks like a bug: with deferral off,
// upstream's UNBOUNDED cached-state growth comes back. That is the promise. A
// kill switch that keeps enforcing the series' bounds is not a kill switch, and
// the growth it would be suppressing is upstream's own, present in stock wlroots
// with or without these patches.
static int disabled_mode_main(void) {
	assert(!commit_fence_deferral_enabled());

	struct wl_display *display = wl_display_create();
	assert(display != NULL);
	struct wl_event_loop *loop = wl_display_get_event_loop(display);

	struct tx tx = {0};
	tx.server = display;
	tx.loop = loop;
	tx_defer_loop = loop;

	struct wlr_compositor *compositor = wlr_compositor_create(display, 6, NULL);
	assert(compositor != NULL);
	assert(wlr_subcompositor_create(display) != NULL);

	tx.new_surface.notify = tx_handle_new_surface;
	wl_signal_add(&compositor->events.new_surface, &tx.new_surface);

	int sv[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	for (int i = 0; i < 2; i++) {
		int fdflags = fcntl(sv[i], F_GETFD);
		assert(fdflags >= 0);
		assert(fcntl(sv[i], F_SETFD, fdflags | FD_CLOEXEC) == 0);
	}
	tx.client = wl_client_create(display, sv[0]);
	assert(tx.client != NULL);
	tx.conn = wl_display_connect_to_fd(sv[1]);
	assert(tx.conn != NULL);

	struct wl_registry *registry = wl_display_get_registry(tx.conn);
	wl_registry_add_listener(registry, &tx_registry_listener, &tx);
	tx_pump(&tx);
	assert(tx.compositor != NULL && tx.subcompositor != NULL);

	// R -> M -> C, not a plain parent/child pair. The multi-cycle path is only
	// reachable when the parent's sequence ADVANCES while this sub-surface holds
	// a lock, and a plain root parent applies its commits immediately, so a
	// two-level tree never exercises the thing being checked. Committing M
	// advances M's sequence while M is itself held by upstream synchronization.
	struct wl_surface *root = wl_compositor_create_surface(tx.compositor);
	struct wl_surface *parent = wl_compositor_create_surface(tx.compositor);
	struct wl_surface *child = wl_compositor_create_surface(tx.compositor);
	struct wl_subsurface *subm = wl_subcompositor_get_subsurface(
		tx.subcompositor, parent, root);
	struct wl_subsurface *sub = wl_subcompositor_get_subsurface(
		tx.subcompositor, child, parent);
	tx_pump(&tx);
	assert(tx.n_surfaces == 3);

	struct wlr_surface *child_s = tx.surfaces[2];
	struct wlr_subsurface *sub_s =
		wlr_subsurface_try_from_wlr_surface(child_s);
	assert(sub_s != NULL);

	// The child commits over and over; the parent never does. Upstream takes one
	// cached-state lock on the child's first commit and returns early on every
	// later one (has_cache), so the states pile up behind that single lock and
	// nothing releases them. The parent must stay silent for this: a parent
	// commit closes the cycle and drains the whole queue, which is exactly the
	// upstream behaviour asserted at the end.
	size_t peak_cycles = 0;
	for (int i = 0; i < COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE * 3; i++) {
		wl_surface_set_buffer_scale(child, 2 + (i % 3));
		wl_surface_commit(child);
		tx_pump(&tx);
		// Advance M's sequence: this is what would make the enabled path open a
		// second cycle, and what upstream answers with its has_cache early
		// return. R never commits, so nothing drains.
		wl_surface_set_buffer_scale(parent, 2 + (i % 5));
		wl_surface_commit(parent);
		tx_pump(&tx);
		if (pending_transactions(sub_s) > peak_cycles) {
			peak_cycles = pending_transactions(sub_s);
		}
	}

	size_t depth = wl_list_length(&child_s->cached);
	printf("D1. disabled mode: child cached depth=%zu (cap would be %d), peak "
		"cycles=%zu, child applied=%d (want depth > cap, 1, 0)\n",
		depth, COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE, peak_cycles,
		child_s->current.scale != 1);

	// Upstream's unbounded growth, restored. If the quota were still running it
	// would have found nothing to coalesce — there are no deferrals — but the
	// counting itself must not happen either.
	assert(depth > (size_t)COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE);
	// Exactly upstream's single lock, and no array behind it.
	assert(peak_cycles == 1);
	// Nothing applied: the parent's own commits are cached behind the child's
	// lock in upstream's model too.
	assert(child_s->current.scale == 1);

	// And the root commit releases the lot, exactly as upstream: the cycles
	// close from the top and the whole subtree drains inside that commit.
	wl_surface_set_buffer_scale(root, 4);
	wl_surface_commit(root);
	tx_pump(&tx);
	printf("D2. root commits: child cached depth=%zu cycles=%zu child scale=%d "
		"(want 0/0/applied)\n", (size_t)wl_list_length(&child_s->cached),
		pending_transactions(sub_s), child_s->current.scale);
	assert(wl_list_length(&child_s->cached) == 0);
	assert(pending_transactions(sub_s) == 0);
	assert(child_s->current.scale != 1);

	wl_subsurface_destroy(sub);
	wl_subsurface_destroy(subm);
	wl_surface_destroy(child);
	wl_surface_destroy(parent);
	wl_surface_destroy(root);
	tx_pump(&tx);

	// --- D3. UPSTREAM RELEASES ON ANY PARENT COMMIT, NOT A MATCHING ONE.
	//
	//         Upstream's subcompositor records no parent sequence: it holds one
	//         lock and drops it on the next parent commit, whichever that is.
	//         The series records a sequence and matches it, which is right when
	//         it holds several cycles — and wrong with the kill switch off,
	//         where it must be upstream request-for-request.
	//
	//         The sequences only diverge when the parent commits BEFORE the
	//         child. D1 above commits child-then-parent every iteration, which
	//         makes them coincide, so it cannot see this. ---
	{
		size_t base = tx.n_surfaces;
		struct wl_surface *dr = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *dm = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *dc = wl_compositor_create_surface(tx.compositor);
		struct wl_subsurface *dsubm = wl_subcompositor_get_subsurface(
			tx.subcompositor, dm, dr);
		struct wl_subsurface *dsubc = wl_subcompositor_get_subsurface(
			tx.subcompositor, dc, dm);
		tx_pump(&tx);
		assert(tx.n_surfaces == base + 3);
		struct wlr_surface *dc_s = tx.surfaces[base + 2];

		// M commits first: cached behind a silent R, and M's sequence advances.
		wl_surface_set_buffer_scale(dm, 3);
		wl_surface_commit(dm);
		tx_pump(&tx);

		// C commits against M's NEW sequence.
		wl_surface_set_buffer_scale(dc, 2);
		wl_surface_commit(dc);
		tx_pump(&tx);

		// R commits: M's update applies, and upstream releases C's lock here
		// even though C's commit was made against a later M sequence.
		wl_surface_set_buffer_scale(dr, 5);
		wl_surface_commit(dr);
		tx_pump(&tx);

		printf("D3. release on any parent commit: child scale=%d (want 2)\n",
			dc_s->current.scale);
		assert(dc_s->current.scale == 2);

		wl_subsurface_destroy(dsubc);
		wl_subsurface_destroy(dsubm);
		wl_surface_destroy(dc);
		wl_surface_destroy(dm);
		wl_surface_destroy(dr);
		tx_pump(&tx);
	}

	wl_registry_destroy(registry);
	wl_compositor_destroy(tx.compositor);
	wl_subcompositor_destroy(tx.subcompositor);
	wl_display_disconnect(tx.conn);
	wl_client_destroy(tx.client);
	wl_list_remove(&tx.new_surface.link);
	wl_display_destroy(display);
	printf("\nALL PASS (disabled mode)\n");
	return 0;
}

int main(void) {
#ifdef NDEBUG
	fputs("NDEBUG must be disabled for tests\n", stderr);
	return 1;
#endif
	wlr_log_init(WLR_ERROR, NULL);
	// A coalesced deferral closes its fence descriptor, so a test that writes to
	// the other end afterwards gets SIGPIPE and dies before its assertions run.
	// That matters for negative controls: a control must fail on the claim it is
	// testing, not on a signal.
	signal(SIGPIPE, SIG_IGN);

	if (!commit_fence_deferral_enabled()) {
		return disabled_mode_main();
	}

	struct wl_display *display = wl_display_create();
	assert(display != NULL);
	struct wl_event_loop *loop = wl_display_get_event_loop(display);

	// Three clients, for the budget tests. The peer ends stay open for the
	// lifetime of the test so the clients stay alive.
	struct wl_client *clients[3];
	int peer_fds[3];
	for (size_t i = 0; i < 3; i++) {
		int sv[2];
		// SOCK_CLOEXEC is a GNU/Linux extension to socketpair(); wlroots
		// targets POSIX and builds with -D_POSIX_C_SOURCE=200809L, so set
		// the flag with fcntl() instead of relying on it.
		assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
		for (int i = 0; i < 2; i++) {
			int fdflags = fcntl(sv[i], F_GETFD);
			assert(fdflags >= 0);
			assert(fcntl(sv[i], F_SETFD, fdflags | FD_CLOEXEC) == 0);
		}
		peer_fds[i] = sv[0];
		clients[i] = wl_client_create(display, sv[1]);
		assert(clients[i] != NULL);
	}

	struct wlr_surface surface;
	// A client rather than NULL: the ledger hangs off the client's display,
	// and a surface with no resource reaches no ledger at all.
	fake_surface_init(&surface, clients[0]);

	// --- 1. env polarity: on unless explicitly disabled. The kill switch
	//        parses through env_parse_bool_default(..., true), driven here
	//        against a scratch variable (the real one is read once and
	//        cached, and the disabled-mode run of this binary covers it). ---
	const char *polarity_var = "WLR_TEST_COMMIT_DEFERRAL_POLARITY";
	unsetenv(polarity_var);
	bool p_unset = env_parse_bool_default(polarity_var, true);
	setenv(polarity_var, "0", 1);
	bool p_zero = env_parse_bool_default(polarity_var, true);
	setenv(polarity_var, "1", 1);
	bool p_one = env_parse_bool_default(polarity_var, true);
	setenv(polarity_var, "yes", 1);
	bool p_junk_on = env_parse_bool_default(polarity_var, true);
	bool p_junk_off = env_parse_bool_default(polarity_var, false);
	unsetenv(polarity_var);
	printf("1. polarity: unset=%d \"0\"=%d \"1\"=%d \"yes\"(def 1)=%d "
		"\"yes\"(def 0)=%d\n", p_unset, p_zero, p_one, p_junk_on, p_junk_off);
	assert(p_unset == true);
	assert(p_zero == false);
	assert(p_one == true);
	// An unparseable value must not silently disable the protection --
	// unknown values fall back to the caller's default, whichever way it goes.
	assert(p_junk_on == true);
	assert(p_junk_off == false);

	// --- 2. a deferral that was only ever initialized still releases the
	//        owner's lock when it is finished. That is the upstream-behaviour
	//        path in linux-drm-syncobj-v1: same teardown, no deferral. ---
	uint32_t inert_seq = wlr_surface_lock_pending(&surface);
	struct fake_deferral inert = { .tag = 'i' };
	commit_deferral_init(&inert.deferral);
	commit_deferral_finish(&inert.deferral, &surface, inert_seq);
	printf("2. init then finish, never started: locks=%zu (want 0)\n",
		surface.pending.cached_state_locks);
	assert(surface.pending.cached_state_locks == 0);

	// --- 3. no outputs: nothing ever applies it, and nothing is supposed to.
	//        There is no timeout; the deferral outlives any deadline. ---
	reset();
	struct fake_deferral lonely = { .tag = 'l' };
	fake_start(&lonely, &surface, no_cost);
	pump(loop, 250);
	printf("3. surface on no output, 250ms elapsed: applied=%d coalesced=%d\n",
		lonely.applied, lonely.coalesced);
	assert(!lonely.applied);
	assert(!lonely.coalesced);
	fake_finish(&lonely);

	// --- a real output for the repaint tests ---
	struct wlr_backend *backend = wlr_headless_backend_create(loop);
	assert(backend != NULL);
	struct wlr_output *output = wlr_headless_add_output(backend, 1920, 1080);
	assert(output != NULL);

	struct wlr_output_state ostate;
	wlr_output_state_init(&ostate);
	wlr_output_state_set_enabled(&ostate, true);
	wlr_output_state_set_custom_mode(&ostate, 1920, 1080, 240000);
	assert(wlr_output_commit_state(output, &ostate));
	wlr_output_state_finish(&ostate);
	printf("   headless output %s enabled=%d refresh=%dmHz\n",
		output->name, output->enabled, output->refresh);
	assert(output->enabled);
	assert(output->refresh == 240000);

	// Stands in for the compositor's own frame handler, registered (as sway
	// does) when the output is created, long before any deferral exists.
	struct wl_listener compositor_frame = { .notify = on_compositor_frame };
	wl_signal_add(&output->events.frame, &compositor_frame);

	struct wlr_surface_output surface_output = {
		.surface = &surface,
		.output = output,
	};
	wl_list_insert(&surface.current_outputs, &surface_output.link);

	// --- 4. THE INVARIANT: repaints must not apply an unready commit ---
	reset();
	struct fake_deferral pending = { .tag = 'p', .ready = false };
	fake_start(&pending, &surface, no_cost);
	for (int i = 0; i < 100; i++) {
		wlr_output_send_frame(output);
	}
	pump(loop, 250);
	printf("4. 100 repaints + 250ms with fences unsignaled: applied=%d "
		"coalesced=%d (want 0/0)\n", pending.applied, pending.coalesced);
	assert(!pending.applied);
	assert(!pending.coalesced);

	// --- 5. once ready, the next repaint applies it, ahead of the
	//        compositor's own frame handler so it joins THAT repaint ---
	pending.ready = true;
	order_counter = 0;
	compositor_frame_order = 0;
	wlr_output_send_frame(output);
	printf("5. ready: applied=%d apply_order=%d compositor_frame_order=%d\n",
		pending.applied, pending.apply_order, compositor_frame_order);
	assert(pending.applied);
	assert(pending.apply_order == 1);
	assert(compositor_frame_order == 2);

	// --- 6. per-surface cap: a client whose fences never signal ---
	reset();
	const int n_commits = COMMIT_DEFERRAL_MAX_OUTSTANDING + 3;
	static struct fake_deferral hung[COMMIT_DEFERRAL_MAX_OUTSTANDING + 3];
	static const char names[] = "abcdefghijklmnop";
	for (int i = 0; i < n_commits; i++) {
		hung[i] = (struct fake_deferral){ .tag = names[i], .ready = false };
		fake_start(&hung[i], &surface, no_cost);
	}
	int live = 0;
	for (int i = 0; i < n_commits; i++) {
		if (!hung[i].coalesced) {
			live++;
		}
	}
	printf("6. %d commits from a never-signalling client: coalesced=%d (%s) "
		"applied=%d live=%d\n", n_commits, coalesced_total, coalesce_log,
		applied_total, live);
	// Exactly the surplus is coalesced, oldest first, and nothing is applied.
	assert(coalesced_total == 3);
	assert(strcmp(coalesce_log, "abc") == 0);
	assert(applied_total == 0);
	assert(live == COMMIT_DEFERRAL_MAX_OUTSTANDING);
	for (int i = 0; i < n_commits; i++) {
		if (!hung[i].coalesced) {
			fake_finish(&hung[i]);
		}
	}

	// --- 7. the per-surface cap is per surface ---
	reset();
	struct wlr_surface other;
	fake_surface_init(&other, clients[0]);
	static struct fake_deferral mixed[2 * COMMIT_DEFERRAL_MAX_OUTSTANDING];
	for (int i = 0; i < 2 * COMMIT_DEFERRAL_MAX_OUTSTANDING; i++) {
		mixed[i] = (struct fake_deferral){ .tag = 'm' };
		fake_start(&mixed[i], i % 2 == 0 ? &surface : &other, no_cost);
	}
	printf("7. %d commits split across two surfaces: coalesced=%d (want 0)\n",
		2 * COMMIT_DEFERRAL_MAX_OUTSTANDING, coalesced_total);
	assert(coalesced_total == 0);
	for (int i = 0; i < 2 * COMMIT_DEFERRAL_MAX_OUTSTANDING; i++) {
		fake_finish(&mixed[i]);
	}
	fake_surface_finish(&other);

	// --- 8. output destroyed mid-deferral: no listener left behind (which
	//        would trip the assertion in wlr_output_finish), and the deferral
	//        keeps waiting rather than being applied ---
	reset();
	struct fake_deferral survivor = { .tag = 's', .ready = false };
	fake_start(&survivor, &surface, no_cost);
	wl_list_remove(&compositor_frame.link);
	wl_list_remove(&surface_output.link);
	wlr_output_destroy(output);
	pump(loop, 100);
	printf("8. output destroyed while deferred: applied=%d coalesced=%d "
		"(want 0/0)\n", survivor.applied, survivor.coalesced);
	assert(!survivor.applied);
	assert(!survivor.coalesced);
	fake_finish(&survivor);

	wlr_backend_destroy(backend);

	// --- 9. resource budgets: bytes and descriptors, per client and overall.
	//        The per-surface cap alone bounds nothing — one client may hold
	//        eight maximum-sized buffers on each of arbitrarily many
	//        surfaces. ---
	{
		reset();
		const size_t chunk = 64 * 1024 * 1024;
		const size_t per_client = COMMIT_DEFERRAL_MAX_CLIENT_BYTES / chunk;
		// One surface per deferral, so only the byte budget can bite.
		static struct wlr_surface budget_surfaces[16];
		static struct fake_deferral budget[16];
		size_t n = 0;

		// Client 0 goes one chunk over its own budget.
		for (size_t i = 0; i <= per_client; i++, n++) {
			fake_surface_init(&budget_surfaces[n], clients[0]);
			budget[n] = (struct fake_deferral){ .tag = '0' };
			fake_start(&budget[n], &budget_surfaces[n],
				(struct commit_deferral_cost){ .bytes = chunk });
		}
		printf("9a. client over byte budget (%zu x %zu MiB, cap %d MiB): "
			"coalesced=%d (%s) applied=%d\n", per_client + 1,
			chunk / (1024 * 1024),
			COMMIT_DEFERRAL_MAX_CLIENT_BYTES / (1024 * 1024),
			coalesced_total, coalesce_log, applied_total);
		assert(coalesced_total == 1);
		assert(strcmp(coalesce_log, "0") == 0);
		assert(applied_total == 0);

		// Client 1's deferrals are unaffected by client 0 being over.
		reset();
		for (size_t i = 0; i < per_client; i++, n++) {
			fake_surface_init(&budget_surfaces[n], clients[1]);
			budget[n] = (struct fake_deferral){ .tag = '1' };
			fake_start(&budget[n], &budget_surfaces[n],
				(struct commit_deferral_cost){ .bytes = chunk });
		}
		printf("9b. a second client within its own budget: coalesced=%d "
			"(want 0)\n", coalesced_total);
		assert(coalesced_total == 0);

		// A third client, each still within the per-client budget, takes the
		// compositor as a whole over the global one. The oldest deferral
		// anywhere pays, which is client 0's.
		reset();
		for (size_t i = 0; i < per_client; i++, n++) {
			fake_surface_init(&budget_surfaces[n], clients[2]);
			budget[n] = (struct fake_deferral){ .tag = '2' };
			fake_start(&budget[n], &budget_surfaces[n],
				(struct commit_deferral_cost){ .bytes = chunk });
		}
		size_t expect = (3 * COMMIT_DEFERRAL_MAX_CLIENT_BYTES -
			COMMIT_DEFERRAL_MAX_TOTAL_BYTES) / chunk;
		printf("9c. three clients over the global budget (cap %d MiB): "
			"coalesced=%d (%s) applied=%d (want %zu, oldest first)\n",
			COMMIT_DEFERRAL_MAX_TOTAL_BYTES / (1024 * 1024), coalesced_total,
			coalesce_log, applied_total, expect);
		assert((size_t)coalesced_total == expect);
		assert(strspn(coalesce_log, "0") == strlen(coalesce_log));
		assert(applied_total == 0);

		for (size_t i = 0; i < n; i++) {
			if (!budget[i].coalesced) {
				fake_finish(&budget[i]);
			}
			fake_surface_finish(&budget_surfaces[i]);
		}

		// Descriptors are budgeted separately, and a client can exhaust them
		// with small buffers.
		reset();
		const size_t fds_each = 16;
		const size_t n_fd = COMMIT_DEFERRAL_MAX_CLIENT_FDS / fds_each + 1;
		static struct wlr_surface fd_surfaces[8];
		static struct fake_deferral fd_budget[8];
		assert(n_fd <= 8);
		for (size_t i = 0; i < n_fd; i++) {
			fake_surface_init(&fd_surfaces[i], clients[0]);
			fd_budget[i] = (struct fake_deferral){ .tag = 'f' };
			fake_start(&fd_budget[i], &fd_surfaces[i],
				(struct commit_deferral_cost){ .fds = fds_each });
		}
		printf("9d. client over fd budget (%zu x %zu fds, cap %d): "
			"coalesced=%d applied=%d\n", n_fd, fds_each,
			COMMIT_DEFERRAL_MAX_CLIENT_FDS, coalesced_total, applied_total);
		assert(coalesced_total == 1);
		assert(applied_total == 0);
		for (size_t i = 0; i < n_fd; i++) {
			if (!fd_budget[i].coalesced) {
				fake_finish(&fd_budget[i]);
			}
			fake_surface_finish(&fd_surfaces[i]);
		}
	}

	// --- 10. the gate: what is and is not a reason to skip deferral.
	//         A cached-state lock is NOT one. A synchronized subsurface holds
	//         exactly such a lock while committing an unsignaled buffer, and
	//         skipping deferral there let the parent's commit release the lock
	//         and push the fence straight into the renderer. ---
	{
		struct wlr_buffer buffer;
		wlr_buffer_init(&buffer, &fake_buffer_impl, 640, 480);

		struct wlr_surface gate;
		fake_surface_init(&gate, NULL);
		enum commit_deferral_gate empty = commit_deferral_gate_surface(&gate);

		fake_attach_pending(&gate, &buffer, 640, 480);
		enum commit_deferral_gate attached = commit_deferral_gate_surface(&gate);

		// Exactly what a synchronized subsurface's commit looks like here.
		gate.pending.cached_state_locks = 1;
		enum commit_deferral_gate locked = commit_deferral_gate_surface(&gate);

		gate.pending.cached_state_locks = 3;
		enum commit_deferral_gate locked3 = commit_deferral_gate_surface(&gate);

		printf("10. gate: no buffer=%d attached=%d locked=%d locked x3=%d "
			"(NO_BUFFER=%d INSPECT=%d)\n", empty, attached, locked, locked3,
			COMMIT_DEFERRAL_GATE_NO_BUFFER, COMMIT_DEFERRAL_GATE_INSPECT);
		assert(empty == COMMIT_DEFERRAL_GATE_NO_BUFFER);
		// COMMIT_DEFERRAL_GATE_NO_FENCE_API on a kernel without the export
		// IOCTL, which is a documented, deliberate exception; anywhere else
		// these must all be INSPECT.
		assert(attached == COMMIT_DEFERRAL_GATE_INSPECT ||
			attached == COMMIT_DEFERRAL_GATE_NO_FENCE_API);
		assert(locked == attached);
		assert(locked3 == attached);

		wlr_buffer_unlock(gate.pending.buffer);
		gate.pending.buffer = NULL;
		fake_surface_finish(&gate);
		wlr_buffer_drop(&buffer);
	}

	// --- 11. locks compose: a state under both a subsurface lock and a fence
	//         lock applies when the LAST of them releases, and not before.
	//         Whichever order they release in. This is the mechanism §19
	//         exercises through the real protocol. ---
	{
		struct wlr_surface sub;
		fake_surface_init(&sub, NULL);
		sub.current.scale = 1;

		// Parent commits first, fence signals second: the state waits for the
		// fence, which is the whole point.
		struct wlr_surface_state *s1 = fake_cache(&sub, 7, 2, 2);
		uint32_t seq1 = s1->seq;
		wlr_surface_unlock_cached(&sub, seq1); // parent commit
		int after_parent = sub.current.scale;
		wlr_surface_unlock_cached(&sub, seq1); // fence signals
		int after_fence = sub.current.scale;

		// Fence signals first, parent commits second: the state waits for the
		// parent, so synchronized subsurfaces keep applying with their parent
		// whenever the fences are ready in time.
		struct wlr_surface_state *s2 = fake_cache(&sub, 8, 3, 2);
		uint32_t seq2 = s2->seq;
		wlr_surface_unlock_cached(&sub, seq2); // fence signals
		int after_fence2 = sub.current.scale;
		wlr_surface_unlock_cached(&sub, seq2); // parent commit
		int after_parent2 = sub.current.scale;

		printf("11. composed locks: parent-then-fence %d->%d, "
			"fence-then-parent %d->%d (want 1->2, 2->3)\n",
			after_parent, after_fence, after_fence2, after_parent2);
		assert(after_parent == 1);
		assert(after_fence == 2);
		assert(after_fence2 == 2);
		assert(after_parent2 == 3);

		// Head-of-list gating: a state still under a fence lock keeps every
		// later state waiting too, so a run of cached states applies in order
		// and in one go once the leading lock comes off. That is what lets a
		// single transaction lock on the root hold a whole cycle's worth of
		// child commits together — see §19 for it driven end to end.
		struct wlr_surface_state *a = fake_cache(&sub, 9, 4, 1);
		struct wlr_surface_state *b = fake_cache(&sub, 10, 5, 0);
		uint32_t seq_a = a->seq;
		int before_a = sub.current.scale;
		wlr_surface_unlock_cached(&sub, seq_a);
		int after_a = sub.current.scale;
		printf("    two cached states, only the first locked: %d then %d "
			"(want 3 then 5)\n", before_a, after_a);
		(void)b;
		assert(before_a == 3);
		assert(after_a == 5);

		fake_surface_finish(&sub);
	}

	// --- 12. stripping the buffer out of a state, cached and pending ---
	{
		struct wlr_buffer buffer;
		wlr_buffer_init(&buffer, &fake_buffer_impl, 640, 480);
		fake_buffer_destroyed = 0;

		struct wlr_surface strip;
		fake_surface_init(&strip, NULL);
		// The surface is currently showing a 320x240 buffer.
		strip.current.buffer_width = 320;
		strip.current.buffer_height = 240;
		strip.pending.seq = 42;

		struct wlr_surface_state *cached = fake_cache(&strip, 7, 1, 0);
		cached->buffer = wlr_buffer_lock(&buffer);
		cached->buffer_width = cached->width = 640;
		cached->buffer_height = cached->height = 480;
		cached->committed |= WLR_SURFACE_STATE_BUFFER |
			WLR_SURFACE_STATE_SURFACE_DAMAGE | WLR_SURFACE_STATE_BUFFER_DAMAGE |
			WLR_SURFACE_STATE_OFFSET;
		cached->dx = 5;
		cached->dy = -3;
		pixman_region32_union_rect(&cached->surface_damage,
			&cached->surface_damage, 0, 0, 640, 480);
		wlr_buffer_drop(&buffer); // the state's lock is now the only one

		assert(commit_deferral_take_discarded_buffer(&strip, 999) == NULL);
		struct wlr_buffer *stripped =
			commit_deferral_take_discarded_buffer(&strip, 7);
		assert(fake_buffer_destroyed == 0);
		wlr_buffer_unlock(stripped);
		printf("12. strip cached: found=%d buffer=%p committed=0x%x size=%dx%d "
			"buffer_size=%dx%d damage_empty=%d buffer_destroyed=%d\n",
			stripped == &buffer, (void *)cached->buffer, cached->committed,
			cached->width, cached->height, cached->buffer_width,
			cached->buffer_height,
			!pixman_region32_not_empty(&cached->surface_damage),
			fake_buffer_destroyed);
		assert(stripped == &buffer);
		assert(cached->buffer == NULL);
		// No WLR_SURFACE_STATE_BUFFER: a committed NULL buffer would unmap the
		// surface, which is not what dropping an undisplayed frame means.
		assert((cached->committed & WLR_SURFACE_STATE_BUFFER) == 0);
		// The application's submitted geometry stays available for validation.
		assert(cached->buffer_width == 640 && cached->buffer_height == 480);
		// The client's buffer is genuinely released — that is the whole point.
		assert(fake_buffer_destroyed == 1);
		// Idempotent: a state with no buffer has nothing left to strip.
		assert(commit_deferral_take_discarded_buffer(&strip, 7) == NULL);

		// The same, on the pending state — which is where every fail-closed
		// path strips, since the commit has not been cached yet.
		struct wlr_buffer buffer2;
		wlr_buffer_init(&buffer2, &fake_buffer_impl, 800, 600);
		fake_buffer_destroyed = 0;
		fake_attach_pending(&strip, &buffer2, 800, 600);
		wlr_buffer_drop(&buffer2);
		struct wlr_buffer *sp =
			commit_deferral_take_discarded_buffer(&strip, strip.pending.seq);
		assert(fake_buffer_destroyed == 0);
		wlr_buffer_unlock(sp);
		printf("    strip pending: found=%d buffer=%p committed=0x%x "
			"size=%dx%d buffer_destroyed=%d\n", sp == &buffer2,
			(void *)strip.pending.buffer, strip.pending.committed,
			strip.pending.width, strip.pending.height, fake_buffer_destroyed);
		assert(sp == &buffer2);
		assert(!pending_has_buffer(&strip));
		assert(strip.pending.width == 800 && strip.pending.height == 600);
		assert(fake_buffer_destroyed == 1);

		wl_list_remove(&cached->cached_state_link);
		fake_state_finish(cached);
		free(cached);
		fake_surface_finish(&strip);
	}

	// --- 13. the real waiter, against real descriptors: deferral holds while
	//         the fence is unsignaled and releases when it signals ---
	{
		struct wlr_buffer buffer;
		wlr_buffer_init(&buffer, &fake_buffer_impl, 640, 480);
		fake_buffer_destroyed = 0;

		struct wlr_surface s;
		fake_surface_init(&s, clients[0]);
		fake_attach_pending(&s, &buffer, 640, 480);
		wlr_buffer_drop(&buffer);

		int fence[2];
		assert(pipe(fence) == 0);
		int fds[1] = { fence[0] };
		commit_deferral_defer_pending_on_fences(&s, loop, fds, 1, 1234);

		pump(loop, 60);
		size_t locked = s.pending.cached_state_locks;
		bool held = pending_has_buffer(&s);

		assert(write(fence[1], "x", 1) == 1);
		pump(loop, 60);

		printf("13. real waiter: while unsignaled locks=%zu buffer=%d; after "
			"signal locks=%zu buffer=%d fence_fd_open=%d\n", locked, held,
			s.pending.cached_state_locks, pending_has_buffer(&s),
			fd_is_open(fence[0]));
		assert(locked == 1);
		assert(held);
		assert(s.pending.cached_state_locks == 0);
		// Applied, not dropped: the buffer is still on the commit.
		assert(pending_has_buffer(&s));
		assert(fake_buffer_destroyed == 0);
		// The waiter owned the descriptor and closed it.
		assert(!fd_is_open(fence[0]));

		close(fence[1]);
		wlr_buffer_unlock(s.pending.buffer);
		s.pending.buffer = NULL;
		fake_surface_finish(&s);
	}

	// Each live sync file costs its own fd and the event loop's duplicate.
	// Signaling one plane of a two-plane wait releases exactly two slots.
	{
		struct wlr_surface s, other;
		fake_surface_init(&s, clients[0]);
		fake_surface_init(&other, clients[0]);
		struct fake_deferral ballast = {0};
		fake_start(&ballast, &other, (struct commit_deferral_cost){
			.fds = COMMIT_DEFERRAL_MAX_CLIENT_FDS - 3,
		});
		int a[2], b[2];
		assert(pipe(a) == 0 && pipe(b) == 0);
		int fds[] = { a[0], b[0] };
		commit_deferral_defer_pending_on_fences(&s, loop, fds, 2, 0);
		commit_deferral_enforce_cached_counts(&s, clients[0]);
		assert(ballast.coalesced);
		assert(s.pending.cached_state_locks == 1);

		assert(write(a[1], "x", 1) == 1);
		assert(wl_event_loop_dispatch(loop, 0) == 0);
		assert(!fd_is_open(a[0]) && fd_is_open(b[0]));
		struct fake_deferral rest = {0};
		fake_start(&rest, &other, (struct commit_deferral_cost){
			.fds = COMMIT_DEFERRAL_MAX_CLIENT_FDS - 2,
		});
		assert(!rest.coalesced && s.pending.cached_state_locks == 1);
		fake_finish(&rest);
		assert(write(b[1], "x", 1) == 1);
		assert(wl_event_loop_dispatch(loop, 0) == 0);
		assert(s.pending.cached_state_locks == 0);
		close(a[1]);
		close(b[1]);
		fake_surface_finish(&s);
		fake_surface_finish(&other);
	}

	// --- 14. a fence that errors instead of signalling. The event loop calls
	//         the readiness handler for HANGUP too, and "the handler ran" is
	//         not "the fence signalled": treating it as ready would apply an
	//         unsignaled buffer. ---
	{
		struct wlr_buffer buffer;
		wlr_buffer_init(&buffer, &fake_buffer_impl, 640, 480);
		fake_buffer_destroyed = 0;

		struct wlr_surface s;
		fake_surface_init(&s, clients[0]);
		s.current.buffer_width = 320;
		s.current.buffer_height = 240;
		fake_attach_pending(&s, &buffer, 640, 480);
		wlr_buffer_drop(&buffer);

		int fence[2];
		assert(pipe(fence) == 0);
		int fds[1] = { fence[0] };
		commit_deferral_defer_pending_on_fences(&s, loop, fds, 1, 1234);

		close(fence[1]); // hangup, with nothing ever written
		pump(loop, 60);

		printf("14. fence hangs up: locks=%zu buffer=%d released=%d "
			"size=%dx%d fence_fd_open=%d\n", s.pending.cached_state_locks,
			pending_has_buffer(&s), fake_buffer_destroyed,
			s.pending.width, s.pending.height, fd_is_open(fence[0]));
		assert(s.pending.cached_state_locks == 0);
		assert(!pending_has_buffer(&s));
		assert(fake_buffer_destroyed == 1);
		assert(s.pending.width == 640 && s.pending.height == 480);
		assert(!fd_is_open(fence[0]));

		fake_surface_finish(&s);
	}

	// --- 15. fail closed when the event source cannot be created. A regular
	//         file cannot be added to an epoll set, so this is a real failure
	//         of wl_event_loop_add_fd(), not a simulated one. ---
	{
		struct wlr_buffer buffer;
		wlr_buffer_init(&buffer, &fake_buffer_impl, 640, 480);
		fake_buffer_destroyed = 0;

		struct wlr_surface s;
		fake_surface_init(&s, clients[0]);
		s.current.buffer_width = 320;
		s.current.buffer_height = 240;
		fake_attach_pending(&s, &buffer, 640, 480);
		wlr_buffer_drop(&buffer);

		int fence[2];
		assert(pipe(fence) == 0);
		int bad = anon_file_fd();
		// The first descriptor is fine, the second is not: the partially armed
		// waiter has to be unwound and the commit still fails closed.
		int fds[2] = { fence[0], bad };
		commit_deferral_defer_pending_on_fences(&s, loop, fds, 2, 1234);

		printf("15. event source failure: locks=%zu buffer=%d released=%d "
			"fds_open=%d/%d\n", s.pending.cached_state_locks,
			pending_has_buffer(&s), fake_buffer_destroyed,
			fd_is_open(fence[0]), fd_is_open(bad));
		assert(s.pending.cached_state_locks == 0);
		assert(!pending_has_buffer(&s));
		assert(fake_buffer_destroyed == 1);
		// Both descriptors were owned by the call and are gone.
		assert(!fd_is_open(fence[0]));
		assert(!fd_is_open(bad));

		close(fence[1]);
		fake_surface_finish(&s);
	}

	// --- 16. fail closed when the waiter cannot be allocated ---
	{
		struct wlr_buffer buffer;
		wlr_buffer_init(&buffer, &fake_buffer_impl, 640, 480);
		fake_buffer_destroyed = 0;

		struct wlr_surface s;
		fake_surface_init(&s, clients[0]);
		s.current.buffer_width = 320;
		s.current.buffer_height = 240;
		fake_attach_pending(&s, &buffer, 640, 480);
		wlr_buffer_drop(&buffer);

		int fence[2];
		assert(pipe(fence) == 0);
		int fds[1] = { fence[0] };
		calloc_fail_countdown = 1; // the waiter is the next allocation
		commit_deferral_defer_pending_on_fences(&s, loop, fds, 1, 1234);
		calloc_fail_countdown = 0;

		printf("16. allocation failure: locks=%zu buffer=%d released=%d "
			"fence_fd_open=%d\n", s.pending.cached_state_locks,
			pending_has_buffer(&s), fake_buffer_destroyed,
			fd_is_open(fence[0]));
		assert(s.pending.cached_state_locks == 0);
		assert(!pending_has_buffer(&s));
		assert(fake_buffer_destroyed == 1);
		assert(!fd_is_open(fence[0]));

		close(fence[1]);
		fake_surface_finish(&s);
	}

	// --- 17. fence collection: a plane whose fences cannot be read is
	//         uninspectable, not idle ---
	{
		int fds[WLR_DMABUF_MAX_PLANES];
		size_t n = 12345;

		struct wlr_buffer shm;
		wlr_buffer_init(&shm, &fake_buffer_impl, 64, 64);
		enum implicit_fence_collect not_dmabuf =
			commit_deferral_collect_implicit_fences(&shm, NULL, fds, &n);
		wlr_buffer_drop(&shm);

		// A descriptor that is not a DMA-BUF: EXPORT_SYNC_FILE fails on it.
		struct fake_dmabuf fake = { .fd = anon_file_fd() };
		wlr_buffer_init(&fake.base, &fake_dmabuf_impl, 64, 64);
		size_t n2 = 12345;
		enum implicit_fence_collect uninspectable =
			commit_deferral_collect_implicit_fences(&fake.base, NULL, fds, &n2);
		wlr_buffer_drop(&fake.base);
		close(fake.fd);

		printf("17. collect: not-a-dmabuf=%d (want %d) unreadable-plane=%d "
			"(want %d) n=%zu\n", not_dmabuf, IMPLICIT_FENCE_COLLECT_NONE,
			uninspectable, IMPLICIT_FENCE_COLLECT_UNINSPECTABLE, n2);
		assert(not_dmabuf == IMPLICIT_FENCE_COLLECT_NONE);
		assert(n == 0);
		assert(uninspectable == IMPLICIT_FENCE_COLLECT_UNINSPECTABLE);
		assert(n2 == 0);
	}

	// --- 19. THE TRANSACTION, driven over the protocol against real
	//         wl_surface and wl_subsurface objects.
	//
	//         A synchronized sub-surface's state is applied by its parent's
	//         commit. A deferral that holds only the child's own cached-state
	//         lock therefore lets the parent apply alone — the parent's new
	//         state on screen against the child's previous content, the
	//         child's landing separately a few milliseconds later, which is
	//         exactly the atomicity synchronized mode exists to provide.
	//         commit_deferral_start() also locks the pending state of the
	//         transaction root, so the parent cannot get there first.
	//
	//         Both cases are here: the child's *first* commit of a parent cycle
	//         (which does hold the subcompositor's lock) and a *second* one
	//         (which does not, because of the has_cache early return in
	//         wlr_subcompositor.c). The second is the one that has no other
	//         defence at all. ---
	{
		struct tx tx = {0};
		tx.server = display;
		tx.loop = loop;
		tx_defer_loop = loop;

		struct wlr_compositor *compositor =
			wlr_compositor_create(display, 6, NULL);
		assert(compositor != NULL);
		assert(wlr_subcompositor_create(display) != NULL);

		tx.new_surface.notify = tx_handle_new_surface;
		wl_signal_add(&compositor->events.new_surface, &tx.new_surface);

		int sv[2];
		// SOCK_CLOEXEC is a GNU/Linux extension to socketpair(); wlroots
		// targets POSIX and builds with -D_POSIX_C_SOURCE=200809L, so set
		// the flag with fcntl() instead of relying on it.
		assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
		for (int i = 0; i < 2; i++) {
			int fdflags = fcntl(sv[i], F_GETFD);
			assert(fdflags >= 0);
			assert(fcntl(sv[i], F_SETFD, fdflags | FD_CLOEXEC) == 0);
		}
		tx.client = wl_client_create(display, sv[0]);
		assert(tx.client != NULL);
		tx.conn = wl_display_connect_to_fd(sv[1]);
		assert(tx.conn != NULL);

		struct wl_registry *registry = wl_display_get_registry(tx.conn);
		wl_registry_add_listener(registry, &tx_registry_listener, &tx);
		tx_pump(&tx);
		assert(tx.compositor != NULL);
		assert(tx.subcompositor != NULL);

		struct wl_surface *parent = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *child = wl_compositor_create_surface(tx.compositor);
		// Synchronized: that is a wl_subsurface's initial mode, and no
		// set_desync request is ever sent below.
		struct wl_subsurface *sub = wl_subcompositor_get_subsurface(
			tx.subcompositor, child, parent);
		tx_pump(&tx);
		assert(tx.n_surfaces == 2);

		tx_parent = (struct tx_watch){ .surface = tx.surfaces[0] };
		tx_child = (struct tx_watch){ .surface = tx.surfaces[1] };
		assert(wlr_subsurface_try_from_wlr_surface(tx_child.surface) != NULL);

		tx_parent.commit.notify = tx_handle_watch_commit;
		tx_child.commit.notify = tx_handle_watch_commit;
		wl_signal_add(&tx_parent.surface->events.commit, &tx_parent.commit);
		wl_signal_add(&tx_child.surface->events.commit, &tx_child.commit);

		tx_defer_surface = tx_child.surface;
		wl_signal_add(&tx_child.surface->events.client_commit,
			&tx_child_client_commit);

		// (a) the child commits behind a fence that has not signalled.
		int fence[2];
		assert(pipe(fence) == 0);
		tx_defer_fence_fd = fence[0];
		wl_surface_set_buffer_scale(child, 2);
		wl_surface_commit(child);
		tx_pump(&tx);
		size_t root_locks = tx_parent.surface->pending.cached_state_locks;

		// (b) the parent commits. Without the transaction lock this is where it
		//     applies on its own, and the test's negative control is exactly
		//     that: drop the lock and tx_parent.order becomes 1 here.
		wl_surface_set_buffer_scale(parent, 3);
		wl_surface_commit(parent);
		tx_pump(&tx);

		printf("19. deferred child, then a parent commit: root lock=%zu "
			"parent_applied=%d child_applied=%d parent_scale=%d "
			"child_scale=%d (want 0/0/0/1/1)\n", root_locks, tx_parent.order,
			tx_child.order, tx_parent.surface->current.scale,
			tx_child.surface->current.scale);
		assert(root_locks == 0);
		assert(tx_parent.order == 0);
		assert(tx_child.order == 0);
		assert(tx_parent.surface->current.scale == 1);
		assert(tx_child.surface->current.scale == 1);

		// (c) the fence signals: the whole transaction applies, the child's
		//     state landing inside the parent's commit, which is where
		//     synchronized sub-surface state is supposed to land.
		assert(write(fence[1], "x", 1) == 1);
		tx_pump(&tx);
		printf("    fence signals: child_order=%d parent_order=%d "
			"child_scale_when_parent_applied=%d parent_scale=%d child_scale=%d "
			"(want 1/2/2/3/2)\n", tx_child.order, tx_parent.order,
			tx_child_scale_when_parent_applied,
			tx_parent.surface->current.scale, tx_child.surface->current.scale);
		assert(tx_child.order == 1);
		assert(tx_parent.order == 2);
		assert(tx_child_scale_when_parent_applied == 2);
		assert(tx_parent.surface->current.scale == 3);
		assert(tx_child.surface->current.scale == 2);
		close(fence[1]);

		// (d) the child commits twice between two parent commits. The
		//     subcompositor locks only the first of them, so the second has
		//     nothing but the fence lock and would apply the instant the fence
		//     signalled — mid-cycle, on its own. The transaction lock is the
		//     only thing holding it.
		tx_order = 0;
		tx_parent.order = tx_child.order = 0;
		tx_child_scale_when_parent_applied = -1;

		int fence2[2];
		assert(pipe(fence2) == 0);

		wl_surface_set_buffer_scale(child, 4);
		wl_surface_commit(child); // first of the cycle: subcompositor lock
		tx_pump(&tx);
		int child_after_first = tx_child.surface->current.scale;

		tx_defer_fence_fd = fence2[0];
		wl_surface_set_buffer_scale(child, 5);
		wl_surface_commit(child); // second: fence lock and transaction lock only
		tx_pump(&tx);

		wl_surface_set_buffer_scale(parent, 6);
		wl_surface_commit(parent);
		tx_pump(&tx);
		int parent_after_commit = tx_parent.surface->current.scale;
		int child_before_signal = tx_child.surface->current.scale;

		assert(write(fence2[1], "x", 1) == 1);
		tx_pump(&tx);
		printf("    child twice per cycle: after 1st child commit scale=%d, "
			"after the parent commit parent=%d child=%d; then child_order=%d "
			"parent_order=%d child_scale_when_parent_applied=%d parent_scale=%d "
			"child_scale=%d (want 2/3/2, then child<parent, 5/6/5)\n",
			child_after_first, parent_after_commit, child_before_signal,
			tx_child.order, tx_parent.order,
			tx_child_scale_when_parent_applied,
			tx_parent.surface->current.scale, tx_child.surface->current.scale);
		assert(child_after_first == 2);
		assert(parent_after_commit == 3);
		assert(child_before_signal == 2);
		assert(tx_child.order != 0 && tx_parent.order != 0);
		assert(tx_child.order < tx_parent.order);
		assert(tx_child_scale_when_parent_applied == 5);
		assert(tx_parent.surface->current.scale == 6);
		assert(tx_child.surface->current.scale == 5);
		close(fence2[1]);

		// --- 20. THE PARENT CONTENT-UPDATE FRONTIER.
		//
		//         (d) above has both child commits inside one parent cycle.
		//         The ordering that breaks is the one where the parent commits
		//         *between* them. The first child commit holds the parent's
		//         state back, so when the second arrives the subcompositor
		//         still has a lock outstanding and upstream's has_cache early
		//         return gives that second commit no parent lock at all — it
		//         then applies the moment its own fence signals, on its own,
		//         outside any parent commit. That is the same atomicity break
		//         the transaction lock was added to close, one content update
		//         further out. One subcompositor lock per parent content
		//         update in flight is what actually closes it. ---
		struct wlr_subsurface *tx_sub =
			wlr_subsurface_try_from_wlr_surface(tx_child.surface);
		assert(tx_sub != NULL);

		int f1[2], f2[2];
		assert(pipe(f1) == 0);
		assert(pipe(f2) == 0);

		// C1, deferred: holds its own cached state and the parent's pending one.
		tx_defer_fence_fd = f1[0];
		wl_surface_set_buffer_scale(child, 7);
		wl_surface_commit(child);
		tx_pump(&tx);
		size_t cycles_after_c1 = pending_transactions(tx_sub);

		// P1. Cached, not applied — the transaction lock is on it.
		wl_surface_set_buffer_scale(parent, 8);
		wl_surface_commit(parent);
		tx_pump(&tx);
		int parent_applied_at_p1 = tx_parent.surface->current.scale;

		// C2, deferred. This is the commit upstream leaves with no parent lock.
		tx_defer_fence_fd = f2[0];
		wl_surface_set_buffer_scale(child, 9);
		wl_surface_commit(child);
		tx_pump(&tx);
		size_t cycles_after_c2 = pending_transactions(tx_sub);

		// C1 signals: P1 applies with C1 inside it, and C2 stays put — it
		// belongs to a parent content update that has not been committed yet.
		tx_order = 0;
		tx_parent.order = tx_child.order = 0;
		tx_child_scale_when_parent_applied = -1;
		assert(write(f1[1], "x", 1) == 1);
		tx_pump(&tx);
		printf("20. frontier: cycles after C1=%zu after C2=%zu; parent at P1"
			"=%d; C1 signals: child_order=%d parent_order=%d "
			"child_scale_when_parent_applied=%d parent=%d child=%d "
			"(want 1/2/1, 1/2/7/8/7)\n", cycles_after_c1, cycles_after_c2,
			parent_applied_at_p1, tx_child.order, tx_parent.order,
			tx_child_scale_when_parent_applied,
			tx_parent.surface->current.scale, tx_child.surface->current.scale);
		// The behaviour first, the lock bookkeeping at the end of the section:
		// a control that removes the fix has to be allowed to reach the
		// assertion about what the client actually sees, rather than tripping
		// on the internal counter that explains it.
		assert(parent_applied_at_p1 == 6);
		assert(tx_child.order == 1);
		assert(tx_parent.order == 2);
		assert(tx_child_scale_when_parent_applied == 7);
		assert(tx_parent.surface->current.scale == 8);
		assert(tx_child.surface->current.scale == 7);

		// C2 signals. Its own fence lock goes; the second subcompositor lock
		// does not. Nothing may apply until the parent commits again — this is
		// the assertion the round-5 defect fails.
		tx_order = 0;
		tx_parent.order = tx_child.order = 0;
		assert(write(f2[1], "x", 1) == 1);
		tx_pump(&tx);
		printf("    C2 signals, parent has not committed: child_applied=%d "
			"child=%d (want 0/7)\n", tx_child.order,
			tx_child.surface->current.scale);
		assert(tx_child.order == 0);
		assert(tx_child.surface->current.scale == 7);

		// P2: now the second child content update lands, inside this commit.
		tx_order = 0;
		tx_parent.order = tx_child.order = 0;
		tx_child_scale_when_parent_applied = -1;
		wl_surface_set_buffer_scale(parent, 10);
		wl_surface_commit(parent);
		tx_pump(&tx);
		printf("    P2 commits: child_order=%d parent_order=%d "
			"child_scale_when_parent_applied=%d parent=%d child=%d "
			"(want 1/2/9/10/9)\n", tx_child.order, tx_parent.order,
			tx_child_scale_when_parent_applied,
			tx_parent.surface->current.scale, tx_child.surface->current.scale);
		assert(tx_child.order == 1);
		assert(tx_parent.order == 2);
		assert(tx_child_scale_when_parent_applied == 9);
		assert(tx_parent.surface->current.scale == 10);
		assert(tx_child.surface->current.scale == 9);

		// The bookkeeping behind all of the above: one subcompositor lock per
		// parent content update in flight, and none left once both applied.
		assert(cycles_after_c1 == 1);
		assert(cycles_after_c2 == 2);
		assert(pending_transactions(tx_sub) == 0);

		close(f1[1]);
		close(f2[1]);

		// --- 21. set_desync before and after a parent claims the child.
		// A pending parent has not claimed the child yet. Once the parent
		// commits the dependency survives a later set_desync.
		int claimed[2];
		assert(pipe(claimed) == 0);
		tx_defer_fence_fd = claimed[0];
		wl_surface_set_buffer_scale(child, 13);
		wl_surface_commit(child);
		wl_surface_set_buffer_scale(parent, 14);
		wl_surface_commit(parent);
		wl_subsurface_set_desync(sub);
		tx_pump(&tx);
		assert(tx_parent.surface->current.scale == 10);
		assert(tx_child.surface->current.scale == 9);
		// This independent child update follows the claimed one. It must be
		// visible only after the parent has applied its own transaction.
		wl_surface_set_buffer_scale(child, 15);
		wl_surface_commit(child);
		// The parent's next commit is still cached because of the claimed
		// child, even though the live synchronization mode has changed.
		wl_surface_commit(parent);
		tx_pump(&tx);
		assert(commit_deferral_cached_count(tx_parent.surface) == 2);
		assert(write(claimed[1], "x", 1) == 1);
		tx_pump(&tx);
		assert(tx_parent.surface->current.scale == 14);
		assert(tx_child_scale_when_parent_applied == 13);
		assert(tx_child.surface->current.scale == 15);
		close(claimed[1]);
		wl_subsurface_set_sync(sub);

		int f3[2];
		assert(pipe(f3) == 0);

		tx_defer_fence_fd = f3[0];
		wl_surface_set_buffer_scale(child, 11);
		wl_surface_commit(child);
		tx_pump(&tx);
		size_t root_locks_before = tx_parent.surface->pending.cached_state_locks;

		wl_subsurface_set_desync(sub);
		tx_pump(&tx);
		size_t root_locks_after = tx_parent.surface->pending.cached_state_locks;

		// The parent owes the child nothing now, so its commit applies at once
		// even though the child's fence is still unsignaled.
		tx_order = 0;
		tx_parent.order = tx_child.order = 0;
		wl_surface_set_buffer_scale(parent, 12);
		wl_surface_commit(parent);
		tx_pump(&tx);
		printf("21. set_desync mid-deferral: root locks %zu -> %zu; parent "
			"commits: parent_order=%d parent=%d child_applied=%d child=%d "
			"(want 0 -> 0, applied 12, child still 15)\n", root_locks_before,
			root_locks_after, tx_parent.order,
			tx_parent.surface->current.scale, tx_child.order,
			tx_child.surface->current.scale);
		assert(root_locks_before == 0);
		assert(root_locks_after == 0);
		assert(tx_parent.order != 0);
		assert(tx_parent.surface->current.scale == 12);
		// The child is still held — by its own fence, which is the only thing
		// that should be holding it now.
		assert(tx_child.order == 0);
		assert(tx_child.surface->current.scale == 15);

		assert(write(f3[1], "x", 1) == 1);
		tx_pump(&tx);
		printf("    fence signals: child=%d (want 11)\n",
			tx_child.surface->current.scale);
		assert(tx_child.surface->current.scale == 11);
		close(f3[1]);

		// --- 22. TWO SYNCHRONIZED SIBLINGS, whose lock queues start at
		//         different parent content updates.
		//
		//         A defers, which holds the parent. The parent commits anyway,
		//         so that update is cached rather than applied. Only then does
		//         sibling B commit — its first lock therefore belongs to the
		//         parent's *next* update, not the one being held. Releasing the
		//         head of each child's queue on every applied parent commit
		//         would hand B's state to the wrong update, and B would end up
		//         applying with nothing holding it at all. The lock has to be
		//         matched to the parent update that owns it. ---
		size_t base = tx.n_surfaces;
		struct wl_surface *sp = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *sa = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *sb = wl_compositor_create_surface(tx.compositor);
		struct wl_subsurface *suba = wl_subcompositor_get_subsurface(
			tx.subcompositor, sa, sp);
		struct wl_subsurface *subb = wl_subcompositor_get_subsurface(
			tx.subcompositor, sb, sp);
		tx_pump(&tx);
		assert(tx.n_surfaces == base + 3);

		struct tx_watch wp = { .surface = tx.surfaces[base] };
		struct tx_watch wa = { .surface = tx.surfaces[base + 1] };
		struct tx_watch wb = { .surface = tx.surfaces[base + 2] };
		wp.commit.notify = tx_handle_watch2_commit;
		wa.commit.notify = tx_handle_watch2_commit;
		wb.commit.notify = tx_handle_watch2_commit;
		wl_signal_add(&wp.surface->events.commit, &wp.commit);
		wl_signal_add(&wa.surface->events.commit, &wa.commit);
		wl_signal_add(&wb.surface->events.commit, &wb.commit);

		struct tx_defer_hook hook_a, hook_b;
		tx_defer_hook_init(&hook_a, wa.surface);
		tx_defer_hook_init(&hook_b, wb.surface);

		struct wlr_subsurface *sub_a =
			wlr_subsurface_try_from_wlr_surface(wa.surface);
		struct wlr_subsurface *sub_b =
			wlr_subsurface_try_from_wlr_surface(wb.surface);
		assert(sub_a != NULL && sub_b != NULL);

		int fa[2], fb[2];
		assert(pipe(fa) == 0);
		assert(pipe(fb) == 0);

		// A defers, holding the parent.
		hook_a.fence_fd = fa[0];
		wl_surface_set_buffer_scale(sa, 2);
		wl_surface_commit(sa);
		tx_pump(&tx);

		// The parent commits: cached, not applied.
		wl_surface_set_buffer_scale(sp, 3);
		wl_surface_commit(sp);
		tx_pump(&tx);
		int parent_after_first = wp.surface->current.scale;

		// B commits only now, so its lock belongs to the parent's NEXT update.
		hook_b.fence_fd = fb[0];
		wl_surface_set_buffer_scale(sb, 4);
		wl_surface_commit(sb);
		tx_pump(&tx);
		struct wlr_surface_state *first_a = wl_container_of(wa.surface->cached.next,
			first_a, cached_state_link);
		struct wlr_surface_state *first_b = wl_container_of(wb.surface->cached.next,
			first_b, cached_state_link);
		bool queues_differ = surface_cache_entry(first_a)->claimed && !surface_cache_entry(first_b)->claimed;

		// A signals: the held parent update applies, with A inside it. B must
		// be untouched — its lock is for an update that has not happened.
		tx_order = 0;
		wp.order = wa.order = wb.order = 0;
		assert(write(fa[1], "x", 1) == 1);
		tx_pump(&tx);
		printf("22. two siblings, queues starting at different parent updates:"
			" differ=%d; parent held at %d; A signals: a_order=%d p_order=%d "
			"b_order=%d a=%d p=%d b=%d (want 1, 1, 1/2/0, 2/3/1)\n",
			queues_differ, parent_after_first, wa.order, wp.order, wb.order,
			wa.surface->current.scale, wp.surface->current.scale,
			wb.surface->current.scale);
		assert(queues_differ);
		assert(parent_after_first == 1);
		assert(wa.order == 1);
		assert(wp.order == 2);
		assert(wb.order == 0);
		assert(wa.surface->current.scale == 2);
		assert(wp.surface->current.scale == 3);
		assert(wb.surface->current.scale == 1);

		// B signals. Its fence is done, but its parent update has not been
		// committed, so it still must not apply. This is the assertion the
		// round-7 defect fails.
		tx_order = 0;
		wp.order = wa.order = wb.order = 0;
		assert(write(fb[1], "x", 1) == 1);
		tx_pump(&tx);
		printf("    B signals, its parent update has not been committed: "
			"b_order=%d b=%d (want 0/1)\n", wb.order,
			wb.surface->current.scale);
		assert(wb.order == 0);
		assert(wb.surface->current.scale == 1);

		// The parent's next update: now B lands, inside that commit.
		tx_order = 0;
		wp.order = wa.order = wb.order = 0;
		wl_surface_set_buffer_scale(sp, 5);
		wl_surface_commit(sp);
		tx_pump(&tx);
		printf("    parent's next update: b_order=%d p_order=%d b=%d p=%d "
			"(want 1/2/4/5)\n", wb.order, wp.order,
			wb.surface->current.scale, wp.surface->current.scale);
		assert(wb.order == 1);
		assert(wp.order == 2);
		assert(wb.surface->current.scale == 4);
		assert(wp.surface->current.scale == 5);
		assert(pending_transactions(sub_a) == 0 && pending_transactions(sub_b) == 0);

		close(fa[1]);
		close(fb[1]);
		wl_list_remove(&wp.commit.link);
		wl_list_remove(&wa.commit.link);
		wl_list_remove(&wb.commit.link);
		wl_list_remove(&hook_a.client_commit.link);
		wl_list_remove(&hook_b.client_commit.link);
		wl_subsurface_destroy(suba);
		wl_subsurface_destroy(subb);
		wl_surface_destroy(sa);
		wl_surface_destroy(sb);
		wl_surface_destroy(sp);
		tx_pump(&tx);

		// --- 23. A DESYNCHRONIZED SUB-SURFACE UNDER A SYNCHRONIZED ONE.
		//
		//         R -> M(sync) -> C(desync). C behaves as synchronized, because
		//         one of its ancestors is, so its commits take a lock. Upstream
		//         opens that lock on subsurface_is_synchronized() and releases
		//         it on the local `synchronized` flag, which does not balance
		//         here: C's own flag is false, so nothing ever releases it and
		//         C is stuck for as long as M stays synchronized. One lock per
		//         parent content update turns that into unbounded growth, so
		//         open and close use the same predicate. ---
		size_t nbase = tx.n_surfaces;
		struct wl_surface *sr = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *sm = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *sc = wl_compositor_create_surface(tx.compositor);
		struct wl_subsurface *subm = wl_subcompositor_get_subsurface(
			tx.subcompositor, sm, sr);
		struct wl_subsurface *subc = wl_subcompositor_get_subsurface(
			tx.subcompositor, sc, sm);
		wl_subsurface_set_desync(subc);
		tx_pump(&tx);
		assert(tx.n_surfaces == nbase + 3);

		struct tx_watch wr = { .surface = tx.surfaces[nbase] };
		struct tx_watch wm = { .surface = tx.surfaces[nbase + 1] };
		struct tx_watch wc = { .surface = tx.surfaces[nbase + 2] };
		wr.commit.notify = tx_handle_watch2_commit;
		wm.commit.notify = tx_handle_watch2_commit;
		wc.commit.notify = tx_handle_watch2_commit;
		wl_signal_add(&wr.surface->events.commit, &wr.commit);
		wl_signal_add(&wm.surface->events.commit, &wm.commit);
		wl_signal_add(&wc.surface->events.commit, &wc.commit);

		struct wlr_subsurface *sub_c =
			wlr_subsurface_try_from_wlr_surface(wc.surface);
		assert(sub_c != NULL);
		// Effectively synchronized despite its own flag being clear.
		assert(subsurface_is_synchronized(sub_c));

		wl_surface_set_buffer_scale(sc, 2);
		wl_surface_commit(sc);
		tx_pump(&tx);
		size_t c_cycles_after_commit = pending_transactions(sub_c);
		wl_surface_set_buffer_scale(sm, 3);
		wl_surface_commit(sm);
		tx_pump(&tx);

		tx_order = 0;
		wr.order = wm.order = wc.order = 0;
		wl_surface_set_buffer_scale(sr, 4);
		wl_surface_commit(sr);
		tx_pump(&tx);
		printf("23. R -> M(sync) -> C(desync): C cycles after its commit=%zu; "
			"R commits: c_order=%d m_order=%d r_order=%d c=%d m=%d r=%d "
			"cycles_left=%zu (want 1, 1/2/3, 2/3/4, 0)\n",
			c_cycles_after_commit, wc.order, wm.order, wr.order,
			wc.surface->current.scale, wm.surface->current.scale,
			wr.surface->current.scale, pending_transactions(sub_c));
		assert(c_cycles_after_commit == 1);
		assert(wc.order == 1);
		assert(wm.order == 2);
		assert(wr.order == 3);
		assert(wc.surface->current.scale == 2);
		assert(wm.surface->current.scale == 3);
		assert(wr.surface->current.scale == 4);
		assert(pending_transactions(sub_c) == 0);

		wl_list_remove(&wr.commit.link);
		wl_list_remove(&wm.commit.link);
		wl_list_remove(&wc.commit.link);
		wl_subsurface_destroy(subc);
		wl_subsurface_destroy(subm);
		wl_surface_destroy(sc);
		wl_surface_destroy(sm);
		wl_surface_destroy(sr);
		tx_pump(&tx);

		// --- 24. set_sync AFTER a desynchronized commit was already deferred.
		//
		//         Whether a commit belongs to a parent's transaction is settled
		//         when the client makes it. A commit made while the sub-surface
		//         was desynchronized is its own content update and holds no
		//         subcompositor lock, so enrolling it into the parent's
		//         transaction afterwards would hold the parent for a child that
		//         would still apply first anyway — a stall that buys nothing.
		size_t dbase = tx.n_surfaces;
		struct wl_surface *sdp = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *sd = wl_compositor_create_surface(tx.compositor);
		struct wl_subsurface *subd = wl_subcompositor_get_subsurface(
			tx.subcompositor, sd, sdp);
		wl_subsurface_set_desync(subd);
		tx_pump(&tx);
		assert(tx.n_surfaces == dbase + 2);

		struct tx_watch wdp = { .surface = tx.surfaces[dbase] };
		struct tx_watch wd = { .surface = tx.surfaces[dbase + 1] };
		wdp.commit.notify = tx_handle_watch2_commit;
		wd.commit.notify = tx_handle_watch2_commit;
		wl_signal_add(&wdp.surface->events.commit, &wdp.commit);
		wl_signal_add(&wd.surface->events.commit, &wd.commit);

		struct tx_defer_hook hook_d;
		tx_defer_hook_init(&hook_d, wd.surface);

		int fd4[2];
		assert(pipe(fd4) == 0);

		hook_d.fence_fd = fd4[0];
		wl_surface_set_buffer_scale(sd, 2);
		wl_surface_commit(sd);
		tx_pump(&tx);
		size_t locks_while_desync = wdp.surface->pending.cached_state_locks;

		wl_subsurface_set_sync(subd);
		tx_pump(&tx);
		size_t locks_after_set_sync = wdp.surface->pending.cached_state_locks;

		tx_order = 0;
		wdp.order = wd.order = 0;
		wl_surface_set_buffer_scale(sdp, 3);
		wl_surface_commit(sdp);
		tx_pump(&tx);
		printf("24. set_sync after a desync commit was deferred: parent locks "
			"%zu -> %zu; parent commits: p_order=%d p=%d d_order=%d d=%d "
			"(want 0 -> 0, applied 3, child still 1)\n", locks_while_desync,
			locks_after_set_sync, wdp.order, wdp.surface->current.scale,
			wd.order, wd.surface->current.scale);
		assert(locks_while_desync == 0);
		assert(locks_after_set_sync == 0);
		assert(wdp.order != 0);
		assert(wdp.surface->current.scale == 3);
		assert(wd.order == 0);
		assert(wd.surface->current.scale == 1);

		assert(write(fd4[1], "x", 1) == 1);
		tx_pump(&tx);
		printf("    fence signals: d=%d (want 2)\n",
			wd.surface->current.scale);
		assert(wd.surface->current.scale == 2);

		// A subsequent synchronized update includes its earlier queued DCU.
		int previous_dcu[2];
		assert(pipe(previous_dcu) == 0);
		wl_subsurface_set_desync(subd);
		hook_d.fence_fd = previous_dcu[0];
		wl_surface_set_buffer_scale(sd, 4);
		wl_surface_commit(sd);
		wl_subsurface_set_sync(subd);
		wl_surface_set_buffer_scale(sd, 5);
		wl_surface_commit(sd);
		wl_surface_set_buffer_scale(sdp, 6);
		wl_surface_commit(sdp);
		tx_pump(&tx);
		assert(wdp.surface->current.scale == 3 && wd.surface->current.scale == 2);
		assert(write(previous_dcu[1], "x", 1) == 1);
		tx_pump(&tx);
		assert(wdp.surface->current.scale == 6 && wd.surface->current.scale == 5);
		assert(wd.order < wdp.order);
		close(previous_dcu[1]);

		// A parent also depends on an earlier independent child update, but
		// its own fence can only hold the synchronized successor.
		wl_subsurface_set_desync(subd);
		tx_pump(&tx);
		uint32_t earlier = wlr_surface_lock_pending(wd.surface);
		wl_surface_set_buffer_scale(sd, 7);
		wl_surface_commit(sd);
		wl_subsurface_set_sync(subd);
		wl_surface_set_buffer_scale(sd, 8);
		wl_surface_commit(sd);
		int parent_wait[2];
		assert(pipe(parent_wait) == 0);
		struct tx_defer_hook parent_hook;
		tx_defer_hook_init(&parent_hook, wdp.surface);
		parent_hook.fence_fd = parent_wait[0];
		wl_surface_commit(sdp);
		tx_pump(&tx);
		assert(commit_deferral_cached_count(wd.surface) == 1);
		wlr_surface_unlock_cached(wd.surface, earlier);
		assert(wd.surface->current.scale == 7);
		assert(write(parent_wait[1], "x", 1) == 1);
		tx_pump(&tx);
		assert(wd.surface->current.scale == 8);
		close(parent_wait[1]);

		// A compositor lock can outlive the fence on the same transaction.
		uint32_t compositor_lock = wlr_surface_lock_pending(wdp.surface);
		int child_wait[2];
		assert(pipe(child_wait) == 0 && pipe(parent_wait) == 0);
		hook_d.fence_fd = child_wait[0];
		parent_hook.fence_fd = parent_wait[0];
		wl_surface_commit(sd);
		wl_surface_commit(sdp);
		tx_pump(&tx);
		assert(commit_deferral_cached_count(wd.surface) == 1);
		assert(commit_deferral_cached_count(wdp.surface) == 1);
		assert(write(child_wait[1], "x", 1) == 1);
		tx_pump(&tx);
		assert(commit_deferral_cached_count(wd.surface) == 1);
		assert(commit_deferral_cached_count(wdp.surface) == 1);
		assert(write(parent_wait[1], "x", 1) == 1);
		tx_pump(&tx);
		assert(!wl_list_empty(&wdp.surface->cached));
		assert(commit_deferral_cached_count(wd.surface) == 0);
		assert(commit_deferral_cached_count(wdp.surface) == 0);
		wlr_surface_unlock_cached(wdp.surface, compositor_lock);
		close(child_wait[1]);
		close(parent_wait[1]);
		wl_list_remove(&parent_hook.client_commit.link);

		close(fd4[1]);
		wl_list_remove(&wdp.commit.link);
		wl_list_remove(&wd.commit.link);
		wl_list_remove(&hook_d.client_commit.link);
		// Detaching the child during parent destruction removes the final
		// constraint. The dying parent discards the cached update.
		uint32_t child_lock = wlr_surface_lock_pending(wd.surface);
		wl_surface_commit(sd);
		wl_surface_commit(sdp);
		tx_pump(&tx);
		assert(!wl_list_empty(&wdp.surface->cached));
		struct wlr_addon dying_parent;
		teardown_watch_surface = wdp.surface;
		teardown_addon_saw_cached = false;
		wlr_addon_init(&dying_parent, &wdp.surface->addons, &dying_parent,
			&teardown_addon_impl);
		wl_surface_destroy(sdp);
		tx_pump(&tx);
		assert(teardown_addon_saw_cached);
		wlr_surface_unlock_cached(wd.surface, child_lock);
		wl_subsurface_destroy(subd);
		wl_surface_destroy(sd);
		tx_pump(&tx);

		test_detached_cache_charges(&tx, false);
		test_detached_cache_charges(&tx, true);

		// --- 26. THE BACKLOG A DEFERRAL INDUCES.
		//
		//         Holding a transaction root stops it applying, so every commit
		//         the client makes to it afterwards is cached instead — each
		//         one pinning a state, its buffer and its callbacks. None of
		//         those is a deferral, so no deferral budget can see them, and
		//         one small in-budget deferred child commit would otherwise let
		//         a client queue unbounded memory behind it. Past the cap the
		//         holder is coalesced and the whole backlog drains. ---
		size_t bbase = tx.n_surfaces;
		struct wl_surface *sbp = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *sbc = wl_compositor_create_surface(tx.compositor);
		struct wl_subsurface *subbc = wl_subcompositor_get_subsurface(
			tx.subcompositor, sbc, sbp);
		tx_pump(&tx);
		assert(tx.n_surfaces == bbase + 2);

		struct tx_watch wbp = { .surface = tx.surfaces[bbase] };
		wbp.commit.notify = tx_handle_watch2_commit;
		wl_signal_add(&wbp.surface->events.commit, &wbp.commit);

		struct tx_defer_hook hook_bc;
		tx_defer_hook_init(&hook_bc, tx.surfaces[bbase + 1]);

		int fbk[2];
		assert(pipe(fbk) == 0);

		// One small deferred child commit, comfortably inside every budget.
		hook_bc.fence_fd = fbk[0];
		wl_surface_set_buffer_scale(sbc, 2);
		wl_surface_commit(sbc);
		tx_pump(&tx);
		assert(wbp.surface->pending.cached_state_locks == 0);

		// Now hammer the parent. Each commit is cached behind the hold.
		size_t peak = 0;
		for (int i = 0; i < COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE * 2; i++) {
			wl_surface_set_buffer_scale(sbp, 2 + (i % 3));
			wl_surface_commit(sbp);
			tx_pump(&tx);
			size_t depth = wl_list_length(&wbp.surface->cached);
			if (depth > peak) {
				peak = depth;
			}
		}
		size_t settled = wl_list_length(&wbp.surface->cached);
		bool fence_still_unsignaled = fd_is_open(fbk[0]);

		printf("26. backlog behind a held root: %d parent commits, peak "
			"cached=%zu settled=%zu, cap=%d, parent_applied=%d (want peak <= "
			"cap+1, settled small, applied)\n",
			COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE * 2, peak, settled,
			COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE, wbp.order != 0);
		// The bound is what is being asserted: without it, peak grows to the
		// full number of parent commits.
		assert(peak <= (size_t)COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE + 1);
		// And it drained rather than merely stopped growing.
		assert(settled <= (size_t)COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE);
		assert(wbp.order != 0);
		// The deferral was coalesced, not applied: its fence never signalled,
		// and the descriptor is closed because the waiter is gone.
		assert(!fence_still_unsignaled);

		close(fbk[1]);
		wl_list_remove(&wbp.commit.link);
		wl_list_remove(&hook_bc.client_commit.link);
		wl_subsurface_destroy(subbc);
		wl_surface_destroy(sbc);
		wl_surface_destroy(sbp);
		tx_pump(&tx);

		// A toplevel's later commits queue behind its own fence.
		size_t tbase = tx.n_surfaces;
		struct wl_surface *stop = wl_compositor_create_surface(tx.compositor);
		tx_pump(&tx);
		assert(tx.n_surfaces == tbase + 1);

		struct tx_watch wtop = { .surface = tx.surfaces[tbase] };
		wtop.commit.notify = tx_handle_watch2_commit;
		wl_signal_add(&wtop.surface->events.commit, &wtop.commit);

		struct tx_defer_hook hook_top;
		tx_defer_hook_init(&hook_top, wtop.surface);

		int ftop[2];
		assert(pipe(ftop) == 0);

		hook_top.fence_fd = ftop[0];
		wl_surface_set_buffer_scale(stop, 2);
		wl_surface_commit(stop);
		tx_pump(&tx);
		assert(wl_list_length(&wtop.surface->cached) == 1);

		size_t top_peak = 0;
		for (int i = 0; i < COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE * 2; i++) {
			wl_surface_set_buffer_scale(stop, 2 + (i % 3));
			wl_surface_commit(stop);
			tx_pump(&tx);
			size_t depth = wl_list_length(&wtop.surface->cached);
			if (depth > top_peak) {
				top_peak = depth;
			}
		}
		printf("    plain surface, no sub-surface: %d commits behind one "
			"deferred one, peak cached=%zu settled=%zu, cap=%d, applied=%d "
			"(want peak <= cap+1, applied)\n",
			COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE * 2, top_peak,
			(size_t)wl_list_length(&wtop.surface->cached),
			COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE, wtop.order != 0);
		assert(top_peak <= (size_t)COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE + 1);
		assert((size_t)wl_list_length(&wtop.surface->cached) <=
			(size_t)COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE);
		assert(wtop.order != 0);
		assert(!fd_is_open(ftop[0]));

		close(ftop[1]);
		wl_list_remove(&wtop.commit.link);
		wl_list_remove(&hook_top.client_commit.link);
		wl_surface_destroy(stop);
		tx_pump(&tx);

		// --- 27. AN ANCESTOR TRANSITION STRANDS A DESCENDANT'S LOCKS.
		//
		//         R -> M(sync) -> C(desync): C is effectively synchronized
		//         through M and takes a lock. Desynchronize M and C stops being
		//         effectively synchronized — but only M's own locks were being
		//         released, so C's sat there under a predicate that no longer
		//         held, and C stayed unapplied. The protocol says a queued
		//         update becomes a desynchronized one when the surface stops
		//         being effectively synchronized, so it has to go at that
		//         moment. ---
		size_t abase = tx.n_surfaces;
		struct wl_surface *sar = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *sam = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *sac = wl_compositor_create_surface(tx.compositor);
		struct wl_subsurface *subam = wl_subcompositor_get_subsurface(
			tx.subcompositor, sam, sar);
		struct wl_subsurface *subac = wl_subcompositor_get_subsurface(
			tx.subcompositor, sac, sam);
		wl_subsurface_set_desync(subac);
		tx_pump(&tx);
		assert(tx.n_surfaces == abase + 3);

		struct tx_watch wac = { .surface = tx.surfaces[abase + 2] };
		wac.commit.notify = tx_handle_watch2_commit;
		wl_signal_add(&wac.surface->events.commit, &wac.commit);
		struct wlr_subsurface *sub_ac =
			wlr_subsurface_try_from_wlr_surface(wac.surface);
		assert(sub_ac != NULL);

		wl_surface_set_buffer_scale(sac, 2);
		wl_surface_commit(sac);
		tx_pump(&tx);
		size_t ac_cycles = pending_transactions(sub_ac);
		int ac_scale_before = wac.surface->current.scale;

		// Desynchronize the ANCESTOR. C's own mode never changes.
		tx_order = 0;
		wac.order = 0;
		wl_subsurface_set_desync(subam);
		tx_pump(&tx);
		printf("27. ancestor set_desync strands a descendant: C cycles before"
			"=%zu after=%zu; C scale %d -> %d, applied=%d (want 1/0, 1 -> 2, "
			"applied)\n", ac_cycles, pending_transactions(sub_ac), ac_scale_before,
			wac.surface->current.scale, wac.order != 0);
		assert(ac_cycles == 1);
		assert(ac_scale_before == 1);
		assert(pending_transactions(sub_ac) == 0);
		assert(wac.order != 0);
		assert(wac.surface->current.scale == 2);

		wl_list_remove(&wac.commit.link);
		wl_subsurface_destroy(subac);
		wl_subsurface_destroy(subam);
		wl_surface_destroy(sac);
		wl_surface_destroy(sam);
		wl_surface_destroy(sar);
		tx_pump(&tx);

		// --- 37. CHARGES MUST BE GIVEN BACK.
		//
		//         Every cached state charged when it is queued has to be
		//         credited when it applies. Nothing else in the suite can see a
		//         missed credit: losing one only makes enforcement MORE eager,
		//         so the symptom is a perfectly healthy client quietly starting
		//         to lose frames after it has been running a while — which
		//         looks like the bound working.
		//
		//         Here one surface defers and resolves 60 times, well past the
		//         per-surface cap of 32. If credit were missing, the count would
		//         cross the cap around the 33rd frame and enforcement would
		//         begin coalescing a client that has done nothing wrong. ---
		size_t cbase2 = tx.n_surfaces;
		struct wl_surface *csurf = wl_compositor_create_surface(tx.compositor);
		tx_pump(&tx);
		assert(tx.n_surfaces == cbase2 + 1);
		struct wlr_surface *csurf_s = tx.surfaces[cbase2];

		struct tx_defer_hook chook;
		tx_defer_hook_init(&chook, csurf_s);

		size_t charge_peak = 0;
		int applied = 0;
		for (int i = 0; i < 60; i++) {
			int cf[2];
			assert(pipe(cf) == 0);
			chook.fence_fd = cf[0];
			wl_surface_set_buffer_scale(csurf, 2 + (i % 3));
			wl_surface_commit(csurf);
			tx_pump(&tx);

			size_t charged = commit_deferral_cached_count(csurf_s);
			if (charged > charge_peak) {
				charge_peak = charged;
			}

			// The fence signals: the commit applies normally, and its charge
			// must go with it. Not asserted — if a missing credit has already
			// caused this frame to be coalesced, the read end is closed and the
			// write fails. That is the defect, and the assertions below are
			// where it should be reported.
			ssize_t signalled = write(cf[1], "x", 1);
			(void)signalled;
			tx_pump(&tx);
			if (csurf_s->current.scale == 2 + (i % 3)) {
				applied++;
			}
			close(cf[1]);
		}

		size_t settled_charge = commit_deferral_cached_count(csurf_s);
		printf("37. charges are credited: 60 defer/resolve cycles, peak "
			"charged=%zu settled=%zu applied=%d (want small, 0, 60)\n",
			charge_peak, settled_charge, applied);
		// Every frame the client sent was shown. This is the assertion a
		// missing credit breaks.
		assert(applied == 60);
		// And the accounting came back to nothing rather than drifting upward.
		assert(settled_charge == 0);
		assert(charge_peak <= 2);

		wl_list_remove(&chook.client_commit.link);
		wl_surface_destroy(csurf);
		tx_pump(&tx);

		// --- 44. A CLIENT DYING WITH LIVE CHARGES RETURNS THEM ALL.
		//
		//         The per-client ledger is keyed on the raw wl_client pointer.
		//         An entry that outlived its client would keep its charge
		//         forever — enforcement quietly tightening against everyone
		//         else — and leave a freed pointer as a lookup key a later
		//         client could be allocated on top of. Here a second client
		//         disconnects while a deferred, charged commit is still live:
		//         resource teardown must credit the charge through the
		//         per-surface record, and the late client-destroy listener
		//         must leave nothing keyed on the dead client. ---
		{
			size_t total_before = commit_deferral_total_cached(display);

			struct tx txb = {0};
			txb.server = display;
			txb.loop = loop;
			int svb[2];
			assert(socketpair(AF_UNIX, SOCK_STREAM, 0, svb) == 0);
			for (int i = 0; i < 2; i++) {
				int fdflags = fcntl(svb[i], F_GETFD);
				assert(fdflags >= 0);
				assert(fcntl(svb[i], F_SETFD, fdflags | FD_CLOEXEC) == 0);
			}
			txb.client = wl_client_create(display, svb[0]);
			assert(txb.client != NULL);
			txb.conn = wl_display_connect_to_fd(svb[1]);
			assert(txb.conn != NULL);
			struct wl_registry *regb = wl_display_get_registry(txb.conn);
			wl_registry_add_listener(regb, &tx_registry_listener, &txb);
			tx_pump(&txb);
			assert(txb.compositor != NULL);

			size_t bbase = tx.n_surfaces;
			struct wl_surface *bsurf =
				wl_compositor_create_surface(txb.compositor);
			tx_pump(&txb);
			assert(tx.n_surfaces == bbase + 1);
			struct wlr_surface *bsurf_s = tx.surfaces[bbase];

			struct tx_defer_hook bhook;
			tx_defer_hook_init(&bhook, bsurf_s);

			int bf[2];
			assert(pipe(bf) == 0);
			bhook.fence_fd = bf[0];
			wl_surface_set_buffer_scale(bsurf, 2);
			wl_surface_commit(bsurf);
			tx_pump(&txb);

			size_t bcharged = commit_deferral_cached_count(bsurf_s);
			size_t total_live = commit_deferral_total_cached(display);

			// The fence never signals; the client goes away with the charge
			// on the books. wl_client_destroy() destroys the resources —
			// which finishes the deferral and credits the charge through the
			// per-surface record — and then emits the LATE destroy signal,
			// where the ledger's listener drops anything a leak left behind.
			wl_list_remove(&bhook.client_commit.link);
			wl_client_destroy(txb.client);

			printf("44. client dies with live charges: charged=%zu, total "
				"%zu -> %zu -> %zu, ledger_empty=%d (want 1, +1 then back, "
				"1)\n", bcharged, total_before, total_live,
				commit_deferral_total_cached(display),
				commit_deferral_client_counts_empty(display));
			assert(bcharged == 1);
			assert(total_live == total_before + 1);
			assert(commit_deferral_total_cached(display) == total_before);
			assert(commit_deferral_client_counts_empty(display));

			close(bf[1]);
			wl_surface_destroy(bsurf);
			wl_registry_destroy(regb);
			wl_compositor_destroy(txb.compositor);
			wl_subcompositor_destroy(txb.subcompositor);
			wl_display_disconnect(txb.conn);
		}

		// --- 46. TWO DISPLAYS: budgets and ledger are per-display, and one
		//         display's teardown leaves the other untouched.
		//
		//         This is what hanging the ledger off the wl_display buys.
		//         With a process-global ledger, two compositor instances in
		//         one process share one budget — four 200MB deferrals split
		//         across two displays sum to 800MB against the 512MB total
		//         cap, and the fourth start coalesces the first display's
		//         oldest commit to pay for the second display's. And nothing
		//         reset the counters at display teardown, so a torn-down
		//         instance's charges kept tightening enforcement forever. ---
		{
			reset();
			struct wl_display *display2 = wl_display_create();
			assert(display2 != NULL);
			int sv46a[2], sv46b[2];
			assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv46a) == 0);
			assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv46b) == 0);
			struct wl_client *client2a = wl_client_create(display2, sv46a[1]);
			struct wl_client *client2b = wl_client_create(display2, sv46b[1]);
			assert(client2a != NULL && client2b != NULL);

			struct wlr_surface s1a, s1b, s2a, s2b;
			fake_surface_init(&s1a, clients[0]);
			fake_surface_init(&s1b, clients[1]);
			fake_surface_init(&s2a, client2a);
			fake_surface_init(&s2b, client2b);

			// 200MB per deferral: under the 256MB per-client cap, 400MB per
			// display under the 512MB total cap — but 800MB across both.
			const struct commit_deferral_cost big =
				{ .bytes = 200u * 1024 * 1024 };
			struct fake_deferral d1a = { .tag = '1' }, d1b = { .tag = '2' };
			struct fake_deferral d2a = { .tag = '3' }, d2b = { .tag = '4' };
			fake_start(&d1a, &s1a, big);
			fake_start(&d1b, &s1b, big);
			fake_start(&d2a, &s2a, big);
			fake_start(&d2b, &s2b, big);

			// Ledger isolation: one charged cached state per display, each
			// total sees only its own.
			size_t base1 = commit_deferral_total_cached(display);
			size_t base2 = commit_deferral_total_cached(display2);
			struct wlr_surface_state *st1 = fake_cache(&s1a, 71, 1, 0);
			commit_deferral_count_cached(&s1a, st1);
			struct wlr_surface_state *st2 = fake_cache(&s2a, 72, 1, 0);
			commit_deferral_count_cached(&s2a, st2);

			printf("46. two displays: coalesced=%d total1=+%zu total2=+%zu "
				"(want 0, +1, +1)\n", coalesced_total,
				commit_deferral_total_cached(display) - base1,
				commit_deferral_total_cached(display2) - base2);
			// The budget-isolation assertion: on a shared ledger the fourth
			// start would have coalesced d1a (compositor scope, oldest).
			assert(coalesced_total == 0);
			assert(commit_deferral_total_cached(display) == base1 + 1);
			assert(commit_deferral_total_cached(display2) == base2 + 1);

			// Tear display 2 down with everything still live: two registered
			// deferrals, a charged record, a client ledger entry. Clients
			// first, the way a compositor exits; the entry goes with its
			// client, the rest is detached when the display dies.
			wl_display_destroy_clients(display2);
			wl_display_destroy(display2);

			// Display 1 noticed nothing.
			assert(commit_deferral_total_cached(display) == base1 + 1);
			assert(!d1a.coalesced && !d1b.coalesced);

			// The orphaned records are inert, not dangling: finishing the
			// detached deferrals only releases their locks, and the detached
			// charge record frees without a ledger to credit.
			fake_finish(&d2a);
			fake_finish(&d2b);
			commit_deferral_uncount_cached(&s2a, st2);
			wl_list_remove(&st2->cached_state_link);
			fake_state_finish(st2);
			free(st2);

			// ...and display 1 still works: credit its charge, finish its
			// deferrals, everything returns to baseline.
			commit_deferral_uncount_cached(&s1a, st1);
			assert(commit_deferral_total_cached(display) == base1);
			wl_list_remove(&st1->cached_state_link);
			fake_state_finish(st1);
			free(st1);
			fake_finish(&d1a);
			fake_finish(&d1b);

			printf("    display 2 torn down live: total1=+0 d1_coalesced=0 "
				"ledger1_empty=%d (want empty)\n",
				commit_deferral_client_counts_empty(display));
			assert(commit_deferral_client_counts_empty(display));

			fake_surface_finish(&s1a);
			fake_surface_finish(&s1b);
			fake_surface_finish(&s2a);
			fake_surface_finish(&s2b);
			close(sv46a[0]);
			close(sv46b[0]);

			// The context is the ONE allocation on the start path, taken for
			// a display's first deferral. Its failure must fail closed like
			// every other arming failure: buffer off the commit.
			struct wl_display *display3 = wl_display_create();
			assert(display3 != NULL);
			int sv46c[2];
			assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv46c) == 0);
			struct wl_client *client3 = wl_client_create(display3, sv46c[1]);
			assert(client3 != NULL);
			struct wlr_surface s3;
			fake_surface_init(&s3, client3);
			// Fail each allocation in the first real wait, including the one
			// that creates the display ledger after the fd has been armed.
			for (int nth = 1; ; nth++) {
				struct wlr_buffer b3;
				wlr_buffer_init(&b3, &fake_buffer_impl, 64, 64);
				fake_buffer_destroyed = 0;
				fake_attach_pending(&s3, &b3, 64, 64);
				wlr_buffer_drop(&b3);
				int fence[2];
				assert(pipe(fence) == 0);
				calloc_fail_countdown = nth;
				commit_deferral_defer_pending_on_fences(&s3,
					wl_display_get_event_loop(display3), fence, 1, 64 * 64 * 4);
				bool allocation_failed = calloc_fail_countdown == 0;
				calloc_fail_countdown = 0;
				if (!allocation_failed) {
					assert(s3.pending.cached_state_locks == 1);
					wl_signal_emit_mutable(&s3.events.destroy, NULL);
				}
				assert(!pending_has_buffer(&s3));
				assert(fake_buffer_destroyed == 1);
				assert(s3.pending.cached_state_locks == 0);
				assert(!fd_is_open(fence[0]));
				close(fence[1]);
				if (!allocation_failed) {
					break;
				}
			}
			fake_surface_finish(&s3);
			wl_display_destroy_clients(display3);
			wl_display_destroy(display3);
			close(sv46c[0]);
		}

		// --- 47-50: SEMANTIC-DRIFT TRIPWIRES.
		//
		//         Four upstream changes in the base's own history rebased
		//         clean against code shaped like this series and were wrong
		//         (fba00c4a, fd870f6d, 6d63871f, a1ed6fca). Each test below
		//         pins the predicate the series depends on, so the next
		//         change of that shape fails a test instead of a user.

		// --- 47. Deferred-commit geometry when scale lives only in the
		//         current state (the fba00c4a class). A cached state does not
		//         carry a scale of its own — fba00c4a was upstream fixing
		//         damage computed from the wrong state for exactly that
		//         reason, on the cached path this series takes MORE often.
		//         Commit at scale 2, then defer a buffer-only commit and let
		//         its fence signal: the applied geometry must be
		//         buffer/scale, with the scale found in the current state. ---
		{
			size_t gbase = tx.n_surfaces;
			struct wl_surface *gsurf =
				wl_compositor_create_surface(tx.compositor);
			tx_pump(&tx);
			assert(tx.n_surfaces == gbase + 1);
			struct wlr_surface *gsurf_s = tx.surfaces[gbase];

			// Scale 2 applies first and lives in current from here on.
			wl_surface_set_buffer_scale(gsurf, 2);
			wl_surface_commit(gsurf);
			tx_pump(&tx);
			assert(gsurf_s->current.scale == 2);

			// A 640x480 buffer injected server-side (this harness has no
			// wl_shm), deferred on a fence the test controls. The commit
			// carries only the buffer bits — no scale.
			struct wlr_buffer gbuf;
			wlr_buffer_init(&gbuf, &fake_buffer_impl, 640, 480);
			fake_attach_pending(gsurf_s, &gbuf, 640, 480);
			wlr_buffer_drop(&gbuf);

			struct tx_defer_hook ghook;
			tx_defer_hook_init(&ghook, gsurf_s);
			int gf[2];
			assert(pipe(gf) == 0);
			ghook.fence_fd = gf[0];
			wl_surface_commit(gsurf);
			tx_pump(&tx);
			// Still deferred: the buffer bits have not reached current.
			assert(!(gsurf_s->current.committed & WLR_SURFACE_STATE_BUFFER));

			ssize_t gw = write(gf[1], "x", 1);
			(void)gw;
			tx_pump(&tx);

			// current.buffer itself is NULL again by now — upstream's
			// surface_commit_state() releases it right after the commit event
			// when no renderer holds it — so the applied bits and the derived
			// geometry are the observables.
			printf("47. deferred geometry, scale only in current: %dx%d "
				"buffer_size=%dx%d committed=0x%x scale=%d "
				"(want 320x240, 640x480, buffer bit, 2)\n",
				gsurf_s->current.width, gsurf_s->current.height,
				gsurf_s->current.buffer_width, gsurf_s->current.buffer_height,
				gsurf_s->current.committed, gsurf_s->current.scale);
			assert(gsurf_s->current.committed & WLR_SURFACE_STATE_BUFFER);
			assert(gsurf_s->current.buffer_width == 640);
			assert(gsurf_s->current.buffer_height == 480);
			assert(gsurf_s->current.scale == 2);
			assert(gsurf_s->current.width == 320);
			assert(gsurf_s->current.height == 240);

			wl_list_remove(&ghook.client_commit.link);
			close(gf[1]);
			wl_surface_destroy(gsurf);
			tx_pump(&tx);
		}

		test_discarded_cursor_offset(&tx);
		test_discarded_resize(&tx, registry);
		test_atomic_buffer_budget(&tx, false);
		test_atomic_buffer_budget(&tx, true);
		test_atomic_rejection(&tx, EXCEED_BUDGET);
		test_atomic_rejection(&tx, ACQUIRE_ERROR);
		test_atomic_rejection(&tx, DISCARD_NO_MEMORY);
		test_budget_error_teardown(&tx);
		test_superseded_atomic_frames(&tx, false);
		test_superseded_atomic_frames(&tx, true);
		test_discarded_layout(&tx);
		test_superseded_needs_next_transaction(&tx);
		test_superseded_null_attachment(&tx);
		test_sustained_stall_shows_frames(&tx, false, 0);
		test_sustained_stall_shows_frames(&tx, true, 0);
		test_sustained_stall_shows_frames(&tx, true, 1);
		test_sustained_stall_shows_frames(&tx, true, 2);
		test_sustained_stall_shows_frames(&tx, true, 3);
		test_shared_buffer_bytes(&tx);
		test_dropped_update_keeps_feedback(&tx);
		test_discarded_xdg_surface(&tx, registry);
		test_unmap_behind_deferred_frames(&tx, registry);
		test_unmap_keeps_child_update(&tx, true, false);
		test_unmap_keeps_child_update(&tx, false, true);
		test_unmap_keeps_child_update(&tx, true, true);
		test_unmap_no_memory(&tx);
		const uint32_t formats[] = { DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888 };
		assert(wlr_shm_create(tx.server, 1, formats, 2));
		test_color_format_at_commit(&tx, false);
		test_color_format_at_commit(&tx, true);
		test_cached_color_surface_destroy(&tx, registry);
		test_session_lock_map(&tx, registry);

		// --- 48. Surface teardown ordering (the 6d63871f class). The ledger
		//         credits through an addon destroy hook, and the syncobj
		//         commit teardown detaches through the destroy signal; both
		//         assume upstream's order in surface_handle_resource_destroy:
		//         destroy signal first, then addon finish, and only then the
		//         cached states. 6d63871f was upstream fixing a use-after-free
		//         born of assuming that order wrongly. ---
		{
			size_t obase = tx.n_surfaces;
			struct wl_surface *osurf =
				wl_compositor_create_surface(tx.compositor);
			tx_pump(&tx);
			assert(tx.n_surfaces == obase + 1);
			struct wlr_surface *osurf_s = tx.surfaces[obase];

			// A cached state that stays cached through teardown: the test
			// holds a pending lock across a commit and never releases it.
			(void)wlr_surface_lock_pending(osurf_s);
			wl_surface_set_buffer_scale(osurf, 3);
			wl_surface_commit(osurf);
			tx_pump(&tx);
			assert(!wl_list_empty(&osurf_s->cached));

			teardown_order_counter = 0;
			teardown_destroy_signal_order = 0;
			teardown_addon_order = 0;
			teardown_addon_saw_cached = false;
			teardown_watch_surface = osurf_s;

			struct wl_listener odestroy = { .notify = handle_teardown_destroy };
			wl_signal_add(&osurf_s->events.destroy, &odestroy);
			struct wlr_addon oaddon;
			wlr_addon_init(&oaddon, &osurf_s->addons, &oaddon,
				&teardown_addon_impl);

			wl_surface_destroy(osurf);
			tx_pump(&tx);

			printf("48. teardown order: destroy_signal=%d addon=%d "
				"addon_saw_cached=%d (want 1, 2, 1)\n",
				teardown_destroy_signal_order, teardown_addon_order,
				teardown_addon_saw_cached);
			assert(teardown_destroy_signal_order == 1);
			assert(teardown_addon_order == 2);
			// Addons are finished BEFORE the cached states are destroyed:
			// this is what lets surface_count_destroy() credit charges for
			// states that still exist.
			assert(teardown_addon_saw_cached);
		}

		// A held grandchild joins the root transaction through a committed middle update.
		size_t mbase = tx.n_surfaces;
		struct wl_surface *mr = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *mm = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *mc = wl_compositor_create_surface(tx.compositor);
		struct wl_subsurface *msubm = wl_subcompositor_get_subsurface(
			tx.subcompositor, mm, mr);
		struct wl_subsurface *msubc = wl_subcompositor_get_subsurface(
			tx.subcompositor, mc, mm);
		tx_pump(&tx);
		assert(tx.n_surfaces == mbase + 3);

		struct wlr_surface *mm_s = tx.surfaces[mbase + 1];
		struct tx_defer_hook mhook;
		tx_defer_hook_init(&mhook, tx.surfaces[mbase + 2]);

		int mfd[2];
		assert(pipe(mfd) == 0);

		// One deferral on C, well inside every deferral budget.
		mhook.fence_fd = mfd[0];
		wl_surface_set_buffer_scale(mc, 2);
		wl_surface_commit(mc);
		tx_pump(&tx);

		// The middle updates belong to no root commit yet.
		for (int i = 0; i <= COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE; i++) {
			wl_surface_commit(mm);
			tx_pump(&tx);
		}
		assert(commit_deferral_cached_count(mm_s) == 0);
		assert(fd_is_open(mfd[0]));
		wl_surface_commit(mr);
		tx_pump(&tx);
		assert(!fd_is_open(mfd[0]));
		assert(wl_list_empty(&mm_s->cached));

		close(mfd[1]);
		wl_list_remove(&mhook.client_commit.link);
		wl_subsurface_destroy(msubc);
		wl_subsurface_destroy(msubm);
		wl_surface_destroy(mc);
		wl_surface_destroy(mm);
		wl_surface_destroy(mr);
		tx_pump(&tx);

		// --- 36. THE PER-CLIENT SCOPE.
		//
		//         Every surface stays UNDER its own cap, so per-surface
		//         enforcement never fires — and the client still pins far more
		//         than any single surface could. This is the shape of the
		//         many-surface DoS: N surfaces each just inside the per-surface
		//         bound. Without a per-client scope nothing stops it. ---
		size_t pbase = tx.n_surfaces;
		const int n_surf = 17; // 17 * 31 = 527 > 512
		const int per_surf = COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE - 1;
		struct wl_surface *psurf[17];
		struct tx_defer_hook phook[17];
		int pfd[17][2];

		for (int i = 0; i < n_surf; i++) {
			psurf[i] = wl_compositor_create_surface(tx.compositor);
		}
		tx_pump(&tx);
		assert(tx.n_surfaces == pbase + (size_t)n_surf);
		for (int i = 0; i < n_surf; i++) {
			tx_defer_hook_init(&phook[i], tx.surfaces[pbase + i]);
			assert(pipe(pfd[i]) == 0);
		}

		// A deferral on each, then per_surf-1 more commits behind it, so each
		// surface holds per_surf charged states: one under its own cap.
		for (int i = 0; i < n_surf; i++) {
			phook[i].fence_fd = pfd[i][0];
			wl_surface_set_buffer_scale(psurf[i], 2);
			wl_surface_commit(psurf[i]);
			tx_pump(&tx);
			for (int j = 1; j < per_surf; j++) {
				wl_surface_set_buffer_scale(psurf[i], 2 + (j % 3));
				wl_surface_commit(psurf[i]);
				tx_pump(&tx);
			}
		}

		int coalesced = 0;
		size_t deepest = 0;
		for (int i = 0; i < n_surf; i++) {
			if (!fd_is_open(pfd[i][0])) {
				coalesced++;
			}
			size_t d = wl_list_length(&tx.surfaces[pbase + i]->cached);
			if (d > deepest) {
				deepest = d;
			}
		}

		printf("36. per-client scope: %d surfaces x %d states = %d, client cap "
			"%d; deferrals coalesced=%d deepest surface=%zu (want some "
			"coalesced, deepest <= per-surface cap+1)\n", n_surf, per_surf,
			n_surf * per_surf, COMMIT_DEFERRAL_MAX_CACHED_PER_CLIENT,
			coalesced, deepest);
		// No single surface ever broke its own cap, so per-surface enforcement
		// cannot be what acted.
		assert(deepest <= (size_t)COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE + 1);
		// The client scope did act.
		assert(coalesced > 0);

		for (int i = 0; i < n_surf; i++) {
			close(pfd[i][1]);
			wl_list_remove(&phook[i].client_commit.link);
			wl_surface_destroy(psurf[i]);
		}
		tx_pump(&tx);

		// --- 34. A synchronized subtree without fences owns no deferral-budget charges.
		size_t ncbase = tx.n_surfaces;
		struct wl_surface *ncr = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *ncm = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *ncc = wl_compositor_create_surface(tx.compositor);
		struct wl_subsurface *ncsubm = wl_subcompositor_get_subsurface(
			tx.subcompositor, ncm, ncr);
		struct wl_subsurface *ncsubc = wl_subcompositor_get_subsurface(
			tx.subcompositor, ncc, ncm);
		tx_pump(&tx);
		assert(tx.n_surfaces == ncbase + 3);

		struct wlr_surface *ncc_s = tx.surfaces[ncbase + 2];
		struct wlr_subsurface *ncsub_c =
			wlr_subsurface_try_from_wlr_surface(ncc_s);
		struct wlr_subsurface *ncsub_m =
			wlr_subsurface_try_from_wlr_surface(tx.surfaces[ncbase + 1]);
		assert(ncsub_c != NULL && ncsub_m != NULL);

		for (int i = 0; i < 40; i++) {
			wl_surface_set_buffer_scale(ncm, 2 + (i % 3));
			wl_surface_commit(ncm);
			tx_pump(&tx);
			wl_surface_set_buffer_scale(ncc, 2 + (i % 5));
			wl_surface_commit(ncc);
			tx_pump(&tx);
		}
		assert(wl_list_length(&ncc_s->cached) == 40);
		assert(commit_deferral_cached_count(ncc_s) == 0);
		assert(ncc_s->current.scale == 1);

		wl_subsurface_destroy(ncsubc);
		wl_subsurface_destroy(ncsubm);
		wl_surface_destroy(ncc);
		wl_surface_destroy(ncm);
		wl_surface_destroy(ncr);
		tx_pump(&tx);

		// A held parent can block a later transaction claiming a batch of child updates.
		size_t kbase = tx.n_surfaces;
		struct wl_surface *kpar = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *kchi = wl_compositor_create_surface(tx.compositor);
		struct wl_subsurface *ksub = wl_subcompositor_get_subsurface(
			tx.subcompositor, kchi, kpar);
		tx_pump(&tx);
		assert(tx.n_surfaces == kbase + 2);
		struct wlr_surface *kpar_s = tx.surfaces[kbase];

		struct tx_defer_hook khook;
		tx_defer_hook_init(&khook, kpar_s);
		int kf[2];
		assert(pipe(kf) == 0);

		// The parent already has a fence when the child submits its batch.
		khook.fence_fd = kf[0];
		wl_surface_set_buffer_scale(kpar, 2);
		wl_surface_commit(kpar);
		tx_pump(&tx);

		struct wlr_surface *kchi_s = tx.surfaces[kbase + 1];
		for (int i = 0; i <= COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE; i++) {
			wl_surface_commit(kchi);
			tx_pump(&tx);
		}
		assert(commit_deferral_cached_count(kchi_s) == 0);
		assert(fd_is_open(kf[0]));
		wl_surface_commit(kpar);
		tx_pump(&tx);
		assert(!fd_is_open(kf[0]));
		assert(wl_list_empty(&kchi_s->cached));

		close(kf[1]);
		wl_list_remove(&khook.client_commit.link);
		wl_subsurface_destroy(ksub);
		wl_surface_destroy(kchi);
		wl_surface_destroy(kpar);
		tx_pump(&tx);

		// A synchronized child can batch its own updates until the parent commits.
		size_t jbase = tx.n_surfaces;
		struct wl_surface *jpar = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *jchi = wl_compositor_create_surface(tx.compositor);
		struct wl_subsurface *jsub = wl_subcompositor_get_subsurface(
			tx.subcompositor, jchi, jpar);
		tx_pump(&tx);
		assert(tx.n_surfaces == jbase + 2);
		struct wlr_surface *jchi_s = tx.surfaces[jbase + 1];

		struct tx_defer_hook jhook;
		tx_defer_hook_init(&jhook, jchi_s);

		int jf1[2], jf2[2];
		assert(pipe(jf1) == 0);
		assert(pipe(jf2) == 0);

		// The parent has not claimed any of these synchronized updates.
		jhook.fence_fd = jf1[0];
		wl_surface_set_buffer_scale(jchi, 2);
		wl_surface_commit(jchi);
		tx_pump(&tx);
		for (int i = 0; i < COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE + 4; i++) {
			wl_surface_commit(jchi);
			tx_pump(&tx);
		}

		assert(commit_deferral_cached_count(jchi_s) == 0);
		assert(fd_is_open(jf1[0]));
		jhook.fence_fd = jf2[0];
		wl_surface_set_buffer_scale(jchi, 3);
		wl_surface_commit(jchi);
		tx_pump(&tx);
		assert(fd_is_open(jf1[0]) && fd_is_open(jf2[0]));

		// Once independent, the queued updates run up against the first wait.
		wl_subsurface_set_desync(jsub);
		tx_pump(&tx);
		assert(!fd_is_open(jf1[0]));
		assert(fd_is_open(jf2[0]));
		assert(commit_deferral_cached_count(jchi_s) == 1);

		close(jf1[1]);
		close(jf2[1]);
		wl_list_remove(&jhook.client_commit.link);
		wl_subsurface_destroy(jsub);
		wl_surface_destroy(jchi);
		wl_surface_destroy(jpar);
		tx_pump(&tx);

		// --- 39. A root commit depends only on grandchild updates claimed by a middle commit.
		size_t hbase = tx.n_surfaces;
		struct wl_surface *hr = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *hm = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *hc = wl_compositor_create_surface(tx.compositor);
		struct wl_subsurface *hsubm = wl_subcompositor_get_subsurface(
			tx.subcompositor, hm, hr);
		struct wl_subsurface *hsubc = wl_subcompositor_get_subsurface(
			tx.subcompositor, hc, hm);
		tx_pump(&tx);
		assert(tx.n_surfaces == hbase + 3);

		struct wlr_surface *hr_s = tx.surfaces[hbase];
		struct wlr_surface *hm_s = tx.surfaces[hbase + 1];
		struct wlr_surface *hc_s = tx.surfaces[hbase + 2];
		struct wlr_subsurface *hsub_c =
			wlr_subsurface_try_from_wlr_surface(hc_s);
		assert(hsub_c != NULL);

		struct tx_defer_hook hhook;
		tx_defer_hook_init(&hhook, hc_s);
		int hfc[2];
		assert(pipe(hfc) == 0);

		// C, undeferred: cycle 1 for M's current update.
		wl_surface_set_buffer_scale(hc, 2);
		wl_surface_commit(hc);
		tx_pump(&tx);
		size_t hcycles_1 = pending_transactions(hsub_c);

		// M, undeferred. Synchronized under a silent R, so it caches and M's
		// pending sequence advances with nothing applying.
		wl_surface_set_buffer_scale(hm, 3);
		wl_surface_commit(hm);
		tx_pump(&tx);

		// C again, and this one is deferred. It belongs to an M update M has not
		// committed, so it needs a cycle of its own.
		hhook.fence_fd = hfc[0];
		wl_surface_set_buffer_scale(hc, 4);
		wl_surface_commit(hc);
		tx_pump(&tx);
		size_t hcycles_2 = pending_transactions(hsub_c);

		// R can apply M and its first C update immediately.
		wl_surface_set_buffer_scale(hr, 5);
		wl_surface_commit(hr);
		tx_pump(&tx);
		int hr_held = hr_s->current.scale;
		int hm_held = hm_s->current.scale;

		// Signaling the newer C update cannot apply it without a new M update.
		assert(write(hfc[1], "x", 1) == 1);
		tx_pump(&tx);

		printf("39. nested claimed update: cycles %zu -> %zu; before signal "
			"R=%d M=%d; after signal R=%d M=%d C=%d (want 1/2, 5/3, 5/3/2)\n",
			hcycles_1, hcycles_2, hr_held, hm_held, hr_s->current.scale,
			hm_s->current.scale, hc_s->current.scale);

		// The root applied before the unrelated fence signaled.
		assert(hr_held == 5);
		assert(hm_held == 3);
		// Only the first C update belonged to M.
		assert(hr_s->current.scale == 5);
		assert(hm_s->current.scale == 3);
		// C's second update belongs to an M update that has not been committed,
		// so it stays put — the cycle taken for it is what keeps it there.
		assert(hc_s->current.scale == 2);
		assert(hcycles_1 == 1);
		assert(hcycles_2 == 2);

		// And it lands once that M update is actually committed and applied.
		wl_surface_set_buffer_scale(hm, 6);
		wl_surface_commit(hm);
		tx_pump(&tx);
		wl_surface_set_buffer_scale(hr, 7);
		wl_surface_commit(hr);
		tx_pump(&tx);
		printf("    M then R commit: M=%d C=%d (want 6/4)\n",
			hm_s->current.scale, hc_s->current.scale);
		assert(hm_s->current.scale == 6);
		assert(hc_s->current.scale == 4);

		// M claims a new C update, then becomes a DCU before R commits.
		// The remaining constraint is the fence on C's third update, which
		// M captures in this same commit.
		int middle_fence[2];
		assert(pipe(middle_fence) == 0);
		hhook.fence_fd = middle_fence[0];
		wl_surface_set_buffer_scale(hc, 6);
		wl_surface_commit(hc);
		wl_surface_set_buffer_scale(hm, 7);
		wl_surface_commit(hm);
		wl_subsurface_set_desync(hsubm);
		tx_pump(&tx);
		assert(hm_s->current.scale == 6 && hc_s->current.scale == 4);
		assert(write(middle_fence[1], "x", 1) == 1);
		tx_pump(&tx);
		assert(hm_s->current.scale == 7 && hc_s->current.scale == 6);
		close(middle_fence[1]);

		close(hfc[1]);
		wl_list_remove(&hhook.client_commit.link);
		wl_subsurface_destroy(hsubc);
		wl_subsurface_destroy(hsubm);
		wl_surface_destroy(hc);
		wl_surface_destroy(hm);
		wl_surface_destroy(hr);
		tx_pump(&tx);

		// --- 38. A DEFERRAL ON THE PARENT STILL NEEDS THE CHILD LOCKED.
		//
		//         wl_surface.commit runs the subcompositor's client_commit
		//         handler BEFORE the deferral for that same commit is created.
		//         So a gate in that handler asking "is a deferral involved?"
		//         answers one commit too early — the child's own deferral does
		//         not exist yet, and if the only other deferral sits on a plain
		//         toplevel parent (root == NULL, invisible to a root-matching
		//         test) the answer is no on both counts.
		//
		//         The child's state then carries a fence lock and no cycle. When
		//         the parent's earlier update applies and drains the queue up to
		//         it, that state is left to apply ALONE the moment its fences
		//         signal — a synchronized child's content update with no parent
		//         commit at all. This is the commonest sub-surface topology
		//         there is, and it is the defect class this series has closed
		//         five times before. ---
		size_t gbase = tx.n_surfaces;
		struct wl_surface *gpar = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *gchi = wl_compositor_create_surface(tx.compositor);
		struct wl_subsurface *gsub = wl_subcompositor_get_subsurface(
			tx.subcompositor, gchi, gpar);
		tx_pump(&tx);
		assert(tx.n_surfaces == gbase + 2);

		struct wlr_surface *gpar_s = tx.surfaces[gbase];
		struct wlr_surface *gchi_s = tx.surfaces[gbase + 1];
		struct wlr_subsurface *gsub_s =
			wlr_subsurface_try_from_wlr_surface(gchi_s);
		assert(gsub_s != NULL);

		struct tx_defer_hook ghook_p, ghook_c;
		tx_defer_hook_init(&ghook_p, gpar_s);
		tx_defer_hook_init(&ghook_c, gchi_s);

		int gfp[2], gfc[2];
		assert(pipe(gfp) == 0);
		assert(pipe(gfc) == 0);

		// 1. Child commits, undeferred. Takes cycle 1 for the parent's current
		//    content update.
		wl_surface_set_buffer_scale(gchi, 2);
		wl_surface_commit(gchi);
		tx_pump(&tx);
		size_t gcycles_1 = pending_transactions(gsub_s);

		// 2. Parent commits WITH an unsignaled fence. Its state is cached, so
		//    its pending sequence advances without anything applying.
		ghook_p.fence_fd = gfp[0];
		wl_surface_set_buffer_scale(gpar, 3);
		wl_surface_commit(gpar);
		tx_pump(&tx);

		// 3. Child commits again, also deferred. This belongs to the parent's
		//    NEXT content update and needs a cycle of its own.
		ghook_c.fence_fd = gfc[0];
		wl_surface_set_buffer_scale(gchi, 4);
		wl_surface_commit(gchi);
		tx_pump(&tx);
		size_t gcycles_2 = pending_transactions(gsub_s);

		// 4. The parent's fence signals: its first update applies, taking the
		//    child's first content update with it.
		assert(write(gfp[1], "x", 1) == 1);
		tx_pump(&tx);
		int gpar_after = gpar_s->current.scale;
		int gchi_after = gchi_s->current.scale;

		// 5. The child's fence signals. Its content update belongs to a parent
		//    update the client has never committed, so nothing may apply.
		assert(write(gfc[1], "x", 1) == 1);
		tx_pump(&tx);

		printf("38. deferral on a plain-toplevel parent: cycles %zu -> %zu; "
			"parent fence: parent=%d child=%d; child fence: child=%d "
			"(want 1/2, 3/2, still 2)\n", gcycles_1, gcycles_2, gpar_after,
			gchi_after, gchi_s->current.scale);

		// What the client sees, first.
		assert(gpar_after == 3);
		assert(gchi_after == 2);
		// THE ASSERTION. Without a cycle for the parent's next update, the
		// child applies alone here and this reads 4.
		assert(gchi_s->current.scale == 2);

		// 6. The parent finally commits that update, and the child's second one
		//    lands inside it.
		wl_surface_set_buffer_scale(gpar, 5);
		wl_surface_commit(gpar);
		tx_pump(&tx);
		printf("    parent commits again: parent=%d child=%d (want 5/4)\n",
			gpar_s->current.scale, gchi_s->current.scale);
		assert(gpar_s->current.scale == 5);
		assert(gchi_s->current.scale == 4);

		// The bookkeeping behind it.
		assert(gcycles_1 == 1);
		assert(gcycles_2 == 2);

		close(gfp[1]);
		close(gfc[1]);
		wl_list_remove(&ghook_p.client_commit.link);
		wl_list_remove(&ghook_c.client_commit.link);
		wl_subsurface_destroy(gsub);
		wl_surface_destroy(gchi);
		wl_surface_destroy(gpar);
		tx_pump(&tx);

		// A wait on one child cannot hold its sibling's unclaimed batch.
		// Once both are claimed, later independent sibling updates do follow
		// the held parent transaction in FIFO order.
		size_t qbase = tx.n_surfaces;
		struct wl_surface *qpar = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *qchi = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *qother = wl_compositor_create_surface(tx.compositor);
		struct wl_subsurface *qsub = wl_subcompositor_get_subsurface(
			tx.subcompositor, qchi, qpar);
		struct wl_subsurface *qother_sub = wl_subcompositor_get_subsurface(
			tx.subcompositor, qother, qpar);
		tx_pump(&tx);
		assert(tx.n_surfaces == qbase + 3);

		struct wlr_surface *qpar_s = tx.surfaces[qbase];
		struct wlr_surface *qchi_s = tx.surfaces[qbase + 1];
		struct wlr_subsurface *qsub_s =
			wlr_subsurface_try_from_wlr_surface(qchi_s);
		assert(qsub_s != NULL);

		struct tx_defer_hook qhook;
		tx_defer_hook_init(&qhook, qchi_s);

		struct wlr_buffer original, next;
		wlr_buffer_init(&original, &fake_buffer_impl, 48, 48);
		wlr_buffer_init(&next, &fake_buffer_impl, 96, 96);
		fake_attach_pending(qchi_s, &original, 48, 48);
		wl_surface_commit(qchi);
		wl_surface_commit(qpar);
		tx_pump(&tx);
		assert(qchi_s->current.width == 48);

		int replacement[2];
		assert(pipe(replacement) == 0);
		qhook.fence_fd = replacement[0];
		fake_attach_pending(qchi_s, &next, 96, 96);
		wl_surface_commit(qchi);
		for (int i = 0; i <= COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE; i++) {
			wl_surface_commit(qother);
			tx_pump(&tx);
		}
		struct wlr_surface *qother_s = tx.surfaces[qbase + 2];
		assert(fd_is_open(replacement[0]));
		assert(commit_deferral_cached_count(qother_s) == 0);
		wl_subsurface_set_desync(qother_sub);
		tx_pump(&tx);
		assert(wl_list_empty(&qother_s->cached));
		assert(write(replacement[1], "x", 1) == 1);
		wl_surface_commit(qpar);
		tx_pump(&tx);
		assert(qchi_s->current.width == 96);
		close(replacement[1]);
		wlr_buffer_drop(&original);
		wlr_buffer_drop(&next);

		int qf1[2], qf2[2];
		assert(pipe(qf1) == 0);
		assert(pipe(qf2) == 0);
		qhook.fence_fd = qf1[0];
		wl_surface_set_buffer_scale(qchi, 2);
		wl_surface_commit(qchi);
		wl_subsurface_set_sync(qother_sub);
		wl_surface_commit(qother);

		// P1 claims C1 and one sibling update.
		wl_surface_set_buffer_scale(qpar, 3);
		wl_surface_commit(qpar);
		tx_pump(&tx);

		// C2, deferred, and belonging to the parent update AFTER P1.
		qhook.fence_fd = qf2[0];
		wl_surface_set_buffer_scale(qchi, 4);
		wl_surface_commit(qchi);
		tx_pump(&tx);
		size_t qcycles_before = pending_transactions(qsub_s);

		// Independent sibling updates now follow its P1-owned FIFO head.
		// This is genuine fence pressure without a parent commit claiming C2.
		assert(commit_deferral_cached_count(qother_s) == 1);
		wl_subsurface_set_desync(qother_sub);
		for (int i = 0; i < COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE * 2; i++) {
			wl_surface_commit(qother);
			tx_pump(&tx);
		}

		printf("33. quota vs transaction atomicity: cycles before=%zu after=%zu "
			"parent=%d child=%d (want 2, >=1, 3, 2 — C1 applied with P1, C2 "
			"held for a parent update that never came)\n", qcycles_before,
			pending_transactions(qsub_s), qpar_s->current.scale, qchi_s->current.scale);

		// What the client sees, first.
		//
		// C1 belongs to P1, so coalescing the deferrals releases the root and
		// both apply together.
		assert(qpar_s->current.scale == 3);
		// C2 belongs to a parent update that has never been committed. If the
		// quota released its cycle, the child would be showing 4 — or one of
		// the hammer scales — with the parent still at P1. That is the
		// transaction split.
		assert(qchi_s->current.scale == 2);
		// And the bookkeeping behind it: a cycle is still held.
		assert(qcycles_before == 2);
		assert(pending_transactions(qsub_s) >= 1);

		close(qf1[1]);
		close(qf2[1]);
		wl_list_remove(&qhook.client_commit.link);
		wl_subsurface_destroy(qother_sub);
		wl_surface_destroy(qother);
		wl_subsurface_destroy(qsub);
		wl_surface_destroy(qchi);
		wl_surface_destroy(qpar);
		tx_pump(&tx);

		// --- 43. An unclaimed DCU still follows an earlier claimed SCU in its FIFO.
		size_t vbase = tx.n_surfaces;
		struct wl_surface *vpar = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *vchi = wl_compositor_create_surface(tx.compositor);
		struct wl_subsurface *vsub = wl_subcompositor_get_subsurface(
			tx.subcompositor, vchi, vpar);
		tx_pump(&tx);
		assert(tx.n_surfaces == vbase + 2);

		struct wlr_surface *vpar_s = tx.surfaces[vbase];
		struct wlr_surface *vchi_s = tx.surfaces[vbase + 1];
		struct wlr_subsurface *vsub_s =
			wlr_subsurface_try_from_wlr_surface(vchi_s);
		assert(vsub_s != NULL);

		struct tx_defer_hook vhook;
		tx_defer_hook_init(&vhook, vpar_s);
		int vf[2];
		assert(pipe(vf) == 0);

		// Defer the PARENT, so its commits cache and its sequence advances
		// without anything applying.
		vhook.fence_fd = vf[0];
		wl_surface_set_buffer_scale(vpar, 2);
		wl_surface_commit(vpar);
		tx_pump(&tx);

		// Child's first update: cycle 1.
		wl_surface_set_buffer_scale(vchi, 3);
		wl_surface_commit(vchi);
		tx_pump(&tx);

		// Parent again: caches behind the deferral, sequence advances again.
		wl_surface_set_buffer_scale(vpar, 4);
		wl_surface_commit(vpar);
		tx_pump(&tx);

		// Child's second update, against the parent's newer sequence: cycle 2.
		wl_surface_set_buffer_scale(vchi, 6);
		wl_surface_commit(vchi);
		tx_pump(&tx);
		size_t vcycles = pending_transactions(vsub_s);

		// The older update has already been claimed by a committed parent;
		// the unclaimed update must still wait for that FIFO predecessor.
		wl_subsurface_set_desync(vsub);
		tx_pump(&tx);
		assert(vcycles == 2);
		assert(vchi_s->current.scale == 1);
		assert(write(vf[1], "x", 1) == 1);
		tx_pump(&tx);
		assert(vchi_s->current.scale == 6);
		assert(wl_list_empty(&vchi_s->cached));

		wl_list_remove(&vhook.client_commit.link);
		close(vf[1]);
		wl_subsurface_destroy(vsub);
		wl_surface_destroy(vchi);
		wl_surface_destroy(vpar);
		tx_pump(&tx);

		// --- 32. THE SWEEP MUST CROSS BOTH CHILD LISTS.
		//
		//         A surface keeps its sub-surfaces in two lists, below and above.
		//         Nothing else in this suite ever puts one in the BELOW list —
		//         get_subsurface always appends to above — so the iterative walk's
		//         below-to-above crossing would otherwise be new, unexercised
		//         code. Same shape as §27: an ancestor desynchronizes and the
		//         descendant's stranded cycle has to be found, except the
		//         descendant sits in its parent's below list. ---
		size_t zbase = tx.n_surfaces;
		struct wl_surface *zsr = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *zsm = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *zsc = wl_compositor_create_surface(tx.compositor);
		struct wl_subsurface *zsubm = wl_subcompositor_get_subsurface(
			tx.subcompositor, zsm, zsr);
		struct wl_subsurface *zsubc = wl_subcompositor_get_subsurface(
			tx.subcompositor, zsc, zsm);
		// Into the BELOW list, which is the point of this section.
		wl_subsurface_place_below(zsubc, zsm);
		wl_subsurface_set_desync(zsubc);
		tx_pump(&tx);
		assert(tx.n_surfaces == zbase + 3);

		struct wlr_surface *zc_s = tx.surfaces[zbase + 2];
		struct wlr_subsurface *zsub_c =
			wlr_subsurface_try_from_wlr_surface(zc_s);
		assert(zsub_c != NULL);
		// It really is in the below list, or this section proves nothing.
		assert(!wl_list_empty(&tx.surfaces[zbase + 1]->pending.subsurfaces_below));

		struct tx_watch zwc = { .surface = zc_s };
		zwc.commit.notify = tx_handle_watch2_commit;
		wl_signal_add(&zc_s->events.commit, &zwc.commit);

		wl_surface_set_buffer_scale(zsc, 2);
		wl_surface_commit(zsc);
		tx_pump(&tx);
		size_t zc_cycles = pending_transactions(zsub_c);

		tx_order = 0;
		zwc.order = 0;
		wl_subsurface_set_desync(zsubm);
		tx_pump(&tx);
		printf("32. stale sweep crosses the below list: cycles before=%zu "
			"after=%zu scale=%d applied=%d (want 1/0/2/1)\n", zc_cycles,
			pending_transactions(zsub_c), zwc.surface->current.scale, zwc.order != 0);
		assert(zc_cycles == 1);
		assert(pending_transactions(zsub_c) == 0);
		assert(zwc.order != 0);
		assert(zwc.surface->current.scale == 2);

		wl_list_remove(&zwc.commit.link);
		wl_subsurface_destroy(zsubc);
		wl_subsurface_destroy(zsubm);
		wl_surface_destroy(zsc);
		wl_surface_destroy(zsm);
		wl_surface_destroy(zsr);
		tx_pump(&tx);

		// --- 31. THE ROLE DIES INSIDE AN APPLYING UNLOCK.
		//
		//         subsurface_release_all_cycles() applies several commits in a
		//         row, and each one runs compositor commit listeners. A listener
		//         may destroy the wl_subsurface. The guard written for this
		//         watched surface->events.destroy only, but wl_subsurface.destroy
		//         takes the ROLE and leaves the wlr_surface alive — so the guard
		//         never fires, the loop keeps going, and the caller then reads a
		//         freed wlr_subsurface. The function returned void, so no caller
		//         could have known either way.
		//
		//         The discriminator here is ASan: without the fix this is a
		//         heap-use-after-free, which a plain assertion cannot see. Run
		//         this section's negative control under -Db_sanitize=address.
		//         The assertions below still pin what the client observes. ---
		size_t ubase = tx.n_surfaces;
		struct wl_surface *upar = wl_compositor_create_surface(tx.compositor);
		struct wl_surface *uchi = wl_compositor_create_surface(tx.compositor);
		struct wl_subsurface *usub = wl_subcompositor_get_subsurface(
			tx.subcompositor, uchi, upar);
		tx_pump(&tx);
		assert(tx.n_surfaces == ubase + 2);

		struct wlr_surface *uchi_s = tx.surfaces[ubase + 1];
		struct wlr_subsurface *usub_s =
			wlr_subsurface_try_from_wlr_surface(uchi_s);
		assert(usub_s != NULL);

		int uf1[2], uf2[2];
		assert(pipe(uf1) == 0);
		assert(pipe(uf2) == 0);

		// Per-surface hook: the tx_defer_fence_fd global defers on §19's child,
		// not on this one.
		struct tx_defer_hook uhook;
		tx_defer_hook_init(&uhook, uchi_s);

		// Two cycles in flight, so the release loop has more than one applying
		// unlock to perform — one is upstream's case and cannot come back to a
		// freed object.
		uhook.fence_fd = uf1[0];
		wl_surface_set_buffer_scale(uchi, 3);
		wl_surface_commit(uchi);
		tx_pump(&tx);
		wl_surface_set_buffer_scale(upar, 4);
		wl_surface_commit(upar);
		tx_pump(&tx);
		uhook.fence_fd = uf2[0];
		wl_surface_set_buffer_scale(uchi, 5);
		wl_surface_commit(uchi);
		tx_pump(&tx);
		size_t ucycles = pending_transactions(usub_s);

		// Let both fences go, so the unlocks apply commits rather than stopping
		// at the first still-deferred one.
		assert(write(uf1[1], "x", 1) == 1);
		assert(write(uf2[1], "x", 1) == 1);
		tx_pump(&tx);

		// Arm the listener, then desynchronize: set_desync releases every cycle,
		// the first applying unlock runs the listener, and the listener destroys
		// the role out from under the loop.
		uaf_target = usub_s;
		uaf_fired = 0;
		struct wl_listener uaf_commit = { .notify = uaf_handle_commit };
		wl_signal_add(&uchi_s->events.commit, &uaf_commit);

		wl_subsurface_set_desync(usub);
		tx_pump(&tx);

		printf("31. role destroyed inside an applying unlock: cycles=%zu "
			"listener_fired=%d role_gone=%d (want 2/1/1)\n", ucycles, uaf_fired,
			wlr_subsurface_try_from_wlr_surface(uchi_s) == NULL);
		assert(ucycles == 2);
		assert(uaf_fired == 1);
		// The role is gone and the surface survived it — exactly the combination
		// the old guard could not detect.
		assert(wlr_subsurface_try_from_wlr_surface(uchi_s) == NULL);

		wl_list_remove(&uaf_commit.link);
		wl_list_remove(&uhook.client_commit.link);
		uaf_target = NULL;
		// The server destroyed this object's resource from inside the release,
		// and wl_subsurface has no destroy event, so the client proxy is stale.
		// Free it locally: wl_subsurface_destroy() would marshal a request to an
		// id the server no longer knows.
		wl_proxy_destroy((struct wl_proxy *)usub);
		close(uf1[1]);
		close(uf2[1]);
		wl_surface_destroy(uchi);
		wl_surface_destroy(upar);
		tx_pump(&tx);

		// --- 29. THE SWEEP MUST BE LINEAR IN THE TREE, NOT EXPONENTIAL.
		//
		//         A settled sub-surface sits in its parent's pending list (from
		//         get_subsurface until destruction) and, once the parent has
		//         committed, in its current list too. A sweep that recurses
		//         through both therefore visits every node twice and costs 2^N
		//         on a chain of depth N — and it runs on ordinary window
		//         teardown, on the compositor's only thread. Depth 22 is 4M
		//         paths, which is seconds; a real client could pick 40.
		//
		//         Walking the pending lists alone is complete, because current
		//         is a strict subset of pending. This section is a timing
		//         guard: linear finishes instantly, and anything exponential
		//         blows the budget by orders of magnitude. ---
		const int chain_depth = 30;
		size_t cbase = tx.n_surfaces;
		struct wl_surface *chain[chain_depth];
		struct wl_subsurface *chain_sub[chain_depth];
		for (int i = 0; i < chain_depth; i++) {
			chain[i] = wl_compositor_create_surface(tx.compositor);
		}
		for (int i = 1; i < chain_depth; i++) {
			chain_sub[i] = wl_subcompositor_get_subsurface(
				tx.subcompositor, chain[i], chain[i - 1]);
		}
		tx_pump(&tx);
		assert(tx.n_surfaces == cbase + (size_t)chain_depth);

		// Settle it: commit bottom-up, then the root, so every node reaches its
		// parent's current list as well as its pending one. That is the state
		// the double walk is quadratic-then-exponential on.
		for (int i = chain_depth - 1; i >= 0; i--) {
			wl_surface_set_buffer_scale(chain[i], 2);
			wl_surface_commit(chain[i]);
			tx_pump(&tx);
		}

		// set_desync on the node just below the root sweeps everything under
		// it. Nothing is stale, so it cannot short-circuit — the full walk runs.
		int64_t sweep_start = now_ms();
		wl_subsurface_set_desync(chain_sub[1]);
		tx_pump(&tx);
		int64_t sweep_ms = now_ms() - sweep_start;

		printf("29. stale-cycle sweep over a settled depth-%d chain: %" PRId64
			"ms (want < 250; the current+pending double walk is 2^%d paths)\n",
			chain_depth, sweep_ms, chain_depth - 1);
		assert(sweep_ms < 250);

		for (int i = chain_depth - 1; i >= 1; i--) {
			wl_subsurface_destroy(chain_sub[i]);
		}
		for (int i = 0; i < chain_depth; i++) {
			wl_surface_destroy(chain[i]);
		}
		tx_pump(&tx);

		wl_list_remove(&tx_parent.commit.link);
		wl_list_remove(&tx_child.commit.link);
		wl_list_remove(&tx_child_client_commit.link);
		wl_list_remove(&tx.new_surface.link);

		wl_subsurface_destroy(sub);
		wl_surface_destroy(child);
		wl_surface_destroy(parent);
		wl_registry_destroy(registry);
		wl_compositor_destroy(tx.compositor);
		wl_subcompositor_destroy(tx.subcompositor);
		wl_display_disconnect(tx.conn);
		wl_client_destroy(tx.client);
	}

	// --- 28. the surface is destroyed while a commit is still deferred.
	//         Finishing the deferral releases the cached-state locks, and that
	//         applies the commit — with the fences still unsignaled. Whether
	//         anything is still looking at the surface's current buffer at that
	//         moment comes down to wl_signal listener order, which libwayland
	//         does not promise and which is not a safety argument. Take the
	//         buffer away first; the rest of the state applies harmlessly. ---
	{
		struct wlr_buffer buffer;
		wlr_buffer_init(&buffer, &fake_buffer_impl, 640, 480);
		fake_buffer_destroyed = 0;

		struct wlr_surface s;
		fake_surface_init(&s, clients[0]);
		s.current.buffer_width = 320;
		s.current.buffer_height = 240;
		fake_attach_pending(&s, &buffer, 640, 480);
		wlr_buffer_drop(&buffer);

		int fence[2];
		assert(pipe(fence) == 0);
		int fds[1] = { fence[0] };
		commit_deferral_defer_pending_on_fences(&s, loop, fds, 1, 1234);
		assert(s.pending.cached_state_locks == 1);

		// The fence never signals; the surface goes away underneath it.
		wl_signal_emit_mutable(&s.events.destroy, NULL);

		printf("28. surface destroyed mid-deferral: locks=%zu buffer=%d "
			"released=%d size=%dx%d fence_fd_open=%d (want 0/0/1/640x480/0)\n",
			s.pending.cached_state_locks, pending_has_buffer(&s),
			fake_buffer_destroyed, s.pending.width, s.pending.height,
			fd_is_open(fence[0]));
		assert(s.pending.cached_state_locks == 0);
		assert(!pending_has_buffer(&s));
		assert(fake_buffer_destroyed == 1);
		assert(s.pending.width == 640 && s.pending.height == 480);
		assert(!fd_is_open(fence[0]));

		close(fence[1]);
		fake_surface_finish(&s);
	}


	fake_surface_finish(&surface);
	for (size_t i = 0; i < 3; i++) {
		close(peer_fds[i]);
	}
	wl_display_destroy(display);
	printf("\nALL PASS\n");
	return 0;
}
