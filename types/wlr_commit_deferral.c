#include <assert.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/render/dmabuf.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/util/log.h>
#include "render/dmabuf.h"
#include "render/wlr_renderer.h"
#include "util/env.h"
#include "util/time.h"
#include "types/wlr_commit_deferral.h"
#include "types/wlr_linux_drm_syncobj_v1.h"
#include "types/wlr_subcompositor.h"

bool commit_fence_deferral_enabled(void) {
	// Default-true: enabled unless WLR_COMMIT_FENCE_DEFERRAL=0, and an
	// unparseable value must not silently disable the protection.
	static int enabled = -1;
	if (enabled == -1) {
		enabled = env_parse_bool_default("WLR_COMMIT_FENCE_DEFERRAL", true);
	}
	return enabled;
}

// Every ledger this module keeps, hung off the wl_display so that budgets are
// per-compositor-instance rather than per-process, and so that everything is
// freed when the display goes. Two wlr_compositors in one process (wlroots
// supports this, and its own test binaries do it) must not share budgets or
// coalesce each other's clients' buffers.
//
// Attached with the standard libwayland idiom: a display-destroy listener
// found again via wl_display_get_destroy_listener(). Looked up lazily; the
// only allocation is the first deferral's, and that failure path fails closed
// (commit_deferral_start() strips the buffer).
//
// The two cached probes are deliberately NOT in here:
// commit_fence_deferral_enabled() reads the process environment and
// implicit_fence_api_available() probes the running kernel — both are
// process-wide properties, and making them per-display would only invite the
// two instances to disagree about facts that cannot differ.
struct commit_deferral_context {
	struct wl_display *display;

	// Every live deferral, oldest first. A list rather than per-surface
	// storage so that starting a deferral cannot fail on allocation: the
	// budgets are a safety valve, and a valve that stops working when memory
	// is tight is no valve. The list is short by construction — the budgets
	// below are precisely what keeps it so — and it is walked only when a
	// deferral starts, i.e. only while some client's fences are outstanding.
	struct wl_list deferrals;

	// Bumped every time a deferral leaves the list. The enforcement loops need
	// to know whether the VICTIM went, and list length cannot tell them: a
	// coalesce applies a commit and runs commit listeners, one of which may
	// start a new deferral, leaving the length unchanged. Comparing lengths
	// then reports "did not unregister" about a coalesce that worked perfectly
	// and abandons a bound that is still exceeded.
	uint64_t generation;

	// Updates dropped over budget since the last log line about them.
	size_t unreported_drops;
	int64_t drops_reported_msec;

	// The cached-state count ledger; see the block comment further down.
	struct wl_list uncounted_waits; // commit_deferral.uncounted_link
	struct wl_list client_counts; // commit_deferral_client_count.link
	size_t total_cached_count;
	struct wl_list over_limit_surfaces; // commit_deferral_surface_count.over_limit_link
	struct wl_list surface_counts; // commit_deferral_surface_count.link

	struct wl_listener display_destroy;
};

static void context_handle_display_destroy(struct wl_listener *listener,
	void *data);

static struct commit_deferral_context *context_find(
		struct wl_display *display) {
	struct wl_listener *listener = wl_display_get_destroy_listener(display,
		context_handle_display_destroy);
	if (listener == NULL) {
		return NULL;
	}
	struct commit_deferral_context *ctx;
	return wl_container_of(listener, ctx, display_destroy);
}

static struct commit_deferral_context *context_get(
		struct wl_display *display) {
	struct commit_deferral_context *ctx = context_find(display);
	if (ctx != NULL) {
		return ctx;
	}
	ctx = calloc(1, sizeof(*ctx));
	if (ctx == NULL) {
		return NULL;
	}
	ctx->display = display;
	wl_list_init(&ctx->deferrals);
	wl_list_init(&ctx->uncounted_waits);
	wl_list_init(&ctx->client_counts);
	wl_list_init(&ctx->surface_counts);
	wl_list_init(&ctx->over_limit_surfaces);
	ctx->display_destroy.notify = context_handle_display_destroy;
	wl_display_add_destroy_listener(display, &ctx->display_destroy);
	return ctx;
}

// The context for the display this surface's client is connected to. NULL for
// a surface with no resource (only hand-built test surfaces), or, with
// `create`, on allocation failure.
static struct commit_deferral_context *context_for_surface(
		struct wlr_surface *surface, bool create) {
	if (surface->resource == NULL) {
		return NULL;
	}
	struct wl_display *display =
		wl_client_get_display(wl_resource_get_client(surface->resource));
	return create ? context_get(display) : context_find(display);
}

struct commit_deferral_output {
	struct commit_deferral *deferral;
	struct wl_list link; // commit_deferral.outputs

	struct wl_listener frame;
	struct wl_listener output_destroy;
};

static void commit_deferral_output_destroy(
		struct commit_deferral_output *entry) {
	if (entry == NULL) {
		return;
	}
	wl_list_remove(&entry->frame.link);
	wl_list_remove(&entry->output_destroy.link);
	wl_list_remove(&entry->link);
	free(entry);
}

static void handle_output_frame(struct wl_listener *listener, void *data) {
	struct commit_deferral_output *entry =
		wl_container_of(listener, entry, frame);
	struct commit_deferral *deferral = entry->deferral;
	// May destroy the deferral (and this entry) if the fences have signaled,
	// so return immediately afterwards. Removing a listener from inside
	// wl_signal_emit_mutable() is supported.
	deferral->apply_if_ready(deferral);
}

static void handle_output_destroy(struct wl_listener *listener, void *data) {
	struct commit_deferral_output *entry =
		wl_container_of(listener, entry, output_destroy);
	// wlr_output_finish() asserts its signals have no listeners left, so the
	// entry has to go. The deferral itself is unaffected: it ends when the
	// fences signal, and losing an early-apply hook only costs latency.
	commit_deferral_output_destroy(entry);
}

void commit_deferral_init(struct commit_deferral *deferral) {
	*deferral = (struct commit_deferral){0};
	wl_list_init(&deferral->link);
	wl_list_init(&deferral->outputs);
	wl_list_init(&deferral->charged_states);
	wl_list_init(&deferral->uncounted_link);
}

// What is outstanding right now, in the three scopes that have a budget.
struct commit_deferral_usage {
	size_t surface_count;
	size_t client_bytes, client_fds;
	size_t total_bytes, total_fds;
};

// A client can attach one buffer to several queued updates of a surface, as
// one that repeats its last frame on every refresh does. The buffer is
// retained once, so only the oldest wait holding it is charged.
static size_t deferral_retained_bytes(struct commit_deferral_context *ctx,
		struct commit_deferral *deferral) {
	struct wlr_surface_state *state =
		surface_find_state(deferral->surface, deferral->cached_seq);
	if (state == NULL || state->buffer == NULL) {
		return deferral->cost.bytes;
	}
	struct commit_deferral *older;
	wl_list_for_each(older, &ctx->deferrals, link) {
		if (older == deferral) {
			break;
		}
		if (older->surface != deferral->surface) {
			continue;
		}
		struct wlr_surface_state *held = surface_find_state(older->surface, older->cached_seq);
		if (held != NULL && held->buffer == state->buffer) {
			return 0;
		}
	}
	return deferral->cost.bytes;
}

static void commit_deferral_measure(struct commit_deferral_context *ctx,
		struct wlr_surface *surface, struct wl_client *client,
		struct commit_deferral_usage *usage) {
	*usage = (struct commit_deferral_usage){0};
	struct commit_deferral *deferral;
	wl_list_for_each(deferral, &ctx->deferrals, link) {
		size_t bytes = deferral_retained_bytes(ctx, deferral);
		usage->total_bytes += bytes;
		usage->total_fds += deferral->cost.fds;
		if (deferral->surface == surface) {
			usage->surface_count++;
		}
		if (client != NULL && deferral->client == client) {
			usage->client_bytes += bytes;
			usage->client_fds += deferral->cost.fds;
		}
	}
}

// A fence may be the last constraint on a parent with ready children, or
// on a child claimed by that parent. Releasing only its buffer would make
// part of the new transaction visible with part of the old one.
static bool can_coalesce(struct commit_deferral *deferral) {
	struct wlr_surface *surface = deferral->surface;
	struct wlr_surface_state *state = surface_find_state(surface, deferral->cached_seq);
	return state == NULL || state->buffer == NULL || state == &surface->pending ||
		!surface_cache_entry_is_atomic(surface_cache_entry(state));
}

static bool client_accepts_errors(struct wl_client *client) {
	return client != NULL && wl_client_get_object(client, 1) != NULL;
}

void commit_deferral_post_client_error(struct wl_client *client,
		const char *format, ...) {
	if (!client_accepts_errors(client)) {
		return;
	}
	char message[128];
	va_list args;
	va_start(args, format);
	vsnprintf(message, sizeof(message), format, args);
	va_end(args);
	pid_t pid = 0;
	wl_client_get_credentials(client, &pid, NULL, NULL);
	wlr_log(WLR_ERROR, "Disconnecting client %d: %s", (int)pid, message);
	wl_client_post_implementation_error(client, "%s", message);
}

// A fence can have completed during this Wayland dispatch, before its fd
// callback runs. Make room from completed work before discarding a frame or
// failing an atomic transaction. A completion can invalidate every waiter.
static bool apply_ready_wait(struct commit_deferral_context *ctx) {
	uint64_t before = ctx->generation;
	struct commit_deferral *deferral;
	wl_list_for_each(deferral, &ctx->deferrals, link) {
		deferral->apply_if_ready(deferral);
		if (ctx->generation != before) {
			return true;
		}
	}
	return false;
}

static bool coalesce_budget_victim(struct commit_deferral_context *ctx,
		struct commit_deferral *victim) {
	uint64_t before = ctx->generation;
	victim->coalesce(victim);
	// Commit listeners may register another wait as this one is removed.
	if (ctx->generation == before) {
		wlr_log(WLR_ERROR, "Coalescing a deferred commit did not unregister it");
		return false;
	}
	return true;
}

// A later independent commit can still follow a previously claimed child
// update on this surface, even after the client changes synchronization mode.
static struct surface_cache_entry *latest_fifo_parent(struct surface_cache_entry *entry) {
	struct wlr_subsurface *sub = wlr_subsurface_try_from_wlr_surface(entry->surface);
	if (sub == NULL || !sub->has_cache) {
		return NULL;
	}
	struct wl_list *head = &entry->surface->cached;
	for (struct wl_list *link = &entry->state.cached_state_link;
			link != head; link = link->prev) {
		struct wlr_surface_state *state = wl_container_of(link, state, cached_state_link);
		struct surface_cache_entry *prior = surface_cache_entry(state);
		if (prior->synchronized && prior->parent != NULL) {
			return prior->parent;
		}
	}
	return NULL;
}

// The fence blocks its own update, its committed owners, and later updates
// in their FIFOs. Sequence distances from current handle 32-bit wraparound.
static bool deferral_blocks(struct commit_deferral *deferral,
		struct surface_cache_entry *target) {
	if (target->surface->resource != NULL &&
			wl_resource_get_client(target->surface->resource) != deferral->client) {
		return false;
	}
	for (; target != NULL; target = latest_fifo_parent(target)) {
		struct wlr_surface *surface = deferral->surface;
		uint32_t seq = deferral->cached_seq;
		do {
			if (surface == target->surface &&
					seq - surface->current.seq <= target->state.seq - surface->current.seq) {
				return true;
			}
			surface = surface_claimed_parent(surface, &seq);
		} while (surface != NULL);
	}
	return false;
}

static struct surface_cache_entry *committed_root(struct surface_cache_entry *entry) {
	while (entry->synchronized && entry->parent != NULL) {
		entry = entry->parent;
	}
	// An unclaimed synchronized batch is waiting for its client's parent commit.
	return entry->synchronized ? NULL : entry;
}

static struct surface_cache_entry *deferral_transaction(struct commit_deferral *deferral) {
	struct wlr_surface_state *state = surface_find_state(deferral->surface, deferral->cached_seq);
	if (state == NULL || state == &deferral->surface->pending) {
		return NULL;
	}
	return committed_root(surface_cache_entry(state));
}

// The members of a transaction are its root and the synchronized updates it
// claims. A claimed independent predecessor can still apply on its own.
static struct surface_cache_entry *transaction_next(struct surface_cache_entry *root,
		struct surface_cache_entry *entry) {
	for (;;) {
		if ((entry == root || entry->synchronized) && !wl_list_empty(&entry->children)) {
			entry = wl_container_of(entry->children.next, entry, parent_link);
		} else {
			while (entry != root && entry->parent_link.next == &entry->parent->children) {
				entry = entry->parent;
			}
			if (entry == root) {
				return NULL;
			}
			entry = wl_container_of(entry->parent_link.next, entry, parent_link);
		}
		if (entry->synchronized) {
			return entry;
		}
	}
}

// A null attachment hides its surface, so it is part of the frame like any
// buffer. On the root it hides every member, which is the frame the client
// committed, and it may apply.
static bool entry_has_attachment(struct surface_cache_entry *root,
		struct surface_cache_entry *entry) {
	return (entry->state.committed & WLR_SURFACE_STATE_BUFFER) &&
		(entry != root || entry->state.buffer != NULL);
}

// A transaction with no attachment left has no new pixels. Its layout can
// still change, so preserve the displayed layout across these updates too.
static bool transaction_shows_nothing(struct surface_cache_entry *root) {
	for (struct surface_cache_entry *entry = root; entry != NULL;
			entry = transaction_next(root, entry)) {
		if (entry->state.committed & WLR_SURFACE_STATE_BUFFER) {
			return false;
		}
	}
	return true;
}

// The first later transaction on the root surface that shows new content.
static struct surface_cache_entry *transaction_replacement(struct surface_cache_entry *root) {
	struct wl_list *head = &root->surface->cached;
	for (struct wl_list *link = root->state.cached_state_link.next;
			link != head; link = link->next) {
		struct wlr_surface_state *later = wl_container_of(link, later, cached_state_link);
		struct surface_cache_entry *later_root = surface_cache_entry(later);
		if (committed_root(later_root) != later_root) {
			return NULL;
		}
		if (!transaction_shows_nothing(later_root)) {
			return later_root;
		}
	}
	return NULL;
}

static bool same_subsurface_layout(struct wl_list *list, struct wl_list *other) {
	struct wl_list *link = other->next;
	struct wlr_subsurface_parent_state *a;
	wl_list_for_each(a, list, link) {
		if (link == other) {
			return false;
		}
		struct wlr_subsurface_parent_state *b = wl_container_of(link, b, link);
		if (a->synced != b->synced || a->x != b->x || a->y != b->y) {
			return false;
		}
		link = link->next;
	}
	return link == other;
}

static bool layout_needs_replacement(struct surface_cache_entry *entry) {
	struct wlr_surface_state *state = &entry->state;
	if (wl_list_empty(&state->subsurfaces_below) && wl_list_empty(&state->subsurfaces_above)) {
		return false;
	}
	// An unchanged nested parent need not be committed again. Compare with
	// the last layout that will be shown, skipping earlier discarded layouts.
	struct wlr_surface_state *previous = &entry->surface->current;
	for (struct wl_list *link = state->cached_state_link.prev;
			link != &entry->surface->cached; link = link->prev) {
		struct wlr_surface_state *prior = wl_container_of(link, prior, cached_state_link);
		if (!surface_cache_entry(prior)->keep_subsurface_layout) {
			previous = prior;
			break;
		}
	}
	return !same_subsurface_layout(&state->subsurfaces_below, &previous->subsurfaces_below) ||
		!same_subsurface_layout(&state->subsurfaces_above, &previous->subsurfaces_above);
}

// The replacement must supply the next attachment and any subsurface layout
// we want to skip. The parent snapshots the entire layout on each commit.
static bool entry_replaced(struct surface_cache_entry *root,
		struct surface_cache_entry *entry, struct surface_cache_entry *replacement) {
	bool attachment = entry_has_attachment(root, entry);
	if (!attachment && !layout_needs_replacement(entry)) {
		return true;
	}
	struct wl_list *head = &entry->surface->cached;
	for (struct wl_list *link = entry->state.cached_state_link.next;
			link != head; link = link->next) {
		struct wlr_surface_state *later = wl_container_of(link, later, cached_state_link);
		struct surface_cache_entry *later_root = committed_root(surface_cache_entry(later));
		if (later_root == replacement) {
			if (!attachment || (later->committed & WLR_SURFACE_STATE_BUFFER)) {
				return true;
			}
		} else if (later_root == NULL || later_root->surface != root->surface ||
				!transaction_shows_nothing(later_root)) {
			return false;
		}
	}
	return false;
}

// One later transaction replaces every attachment of this one, and nothing
// new shows on those surfaces in between. Dropping all of them shows the
// previous frame on every member until that transaction shows the next.
static bool transaction_superseded(struct commit_deferral *deferral) {
	struct surface_cache_entry *root = deferral_transaction(deferral);
	if (root == NULL || root->claimed) {
		return false;
	}
	struct surface_cache_entry *replacement = transaction_replacement(root);
	if (replacement == NULL) {
		return false;
	}
	for (struct surface_cache_entry *entry = root; entry != NULL;
			entry = transaction_next(root, entry)) {
		if (entry->failed || !entry_replaced(root, entry, replacement)) {
			return false;
		}
	}
	return true;
}

static void keep_layout_until_replacement(struct surface_cache_entry *entry,
		struct surface_cache_entry *replacement) {
	if (!layout_needs_replacement(entry)) {
		return;
	}
	// A bufferless commit between the two carries the same submitted layout
	// forward, even if it doesn't mention any of the children again.
	struct wlr_surface_state *state = &entry->state;
	while (committed_root(surface_cache_entry(state)) != replacement) {
		surface_cache_entry(state)->keep_subsurface_layout = true;
		assert(state->cached_state_link.next != &entry->surface->cached);
		state = wl_container_of(state->cached_state_link.next, state, cached_state_link);
	}
}

static struct wlr_buffer *strip_state_buffer(struct wlr_surface *surface,
		struct wlr_surface_state *state) {
	// The release point belongs to the discarded attachment. Its submitted
	// dimensions remain available for validation of later client commits.
	linux_drm_syncobj_v1_discard_buffer(surface, state);
	struct wlr_buffer *buffer = state->buffer;
	state->buffer = NULL;
	state->committed &= ~WLR_SURFACE_STATE_BUFFER;
	state->committed |= WLR_SURFACE_STATE_BUFFER_DISCARDED;
	return buffer;
}

static bool drop_superseded_transaction(struct commit_deferral_context *ctx,
		struct commit_deferral *victim) {
	struct surface_cache_entry *root = deferral_transaction(victim);
	struct surface_cache_entry *replacement = transaction_replacement(root);
	size_t n = 0;
	for (struct surface_cache_entry *entry = root; entry != NULL;
			entry = transaction_next(root, entry)) {
		n += entry_has_attachment(root, entry);
	}
	// Releasing a buffer can run compositor code. Reserve all the space
	// before stripping any member, and keep the buffers until all waits end.
	struct wl_array buffers;
	wl_array_init(&buffers);
	if (n > 0 && wl_array_add(&buffers, n * sizeof(struct wlr_buffer *)) == NULL) {
		if (client_accepts_errors(victim->client)) {
			wlr_log(WLR_ERROR, "No memory to discard a synchronized surface update");
			wl_client_post_no_memory(victim->client);
		}
		return false;
	}

	// The root is unclaimed and every other member is synchronized with it.
	// Pin it so that finishing a wait can update the dependency counts but
	// cannot dispatch any commit listeners while we walk the remaining waits.
	root->state.cached_state_locks++;
	struct wlr_buffer **held = buffers.data;
	size_t i = 0;
	for (struct surface_cache_entry *entry = root; entry != NULL;
			entry = transaction_next(root, entry)) {
		keep_layout_until_replacement(entry, replacement);
		if (entry_has_attachment(root, entry)) {
			held[i++] = strip_state_buffer(entry->surface, &entry->state);
		}
	}
	bool finished = true;
	struct commit_deferral *wait, *tmp;
	wl_list_for_each_safe(wait, tmp, &ctx->deferrals, link) {
		struct wlr_surface_state *state = surface_find_state(wait->surface, wait->cached_seq);
		if (state != NULL && state != &wait->surface->pending &&
				(state->committed & WLR_SURFACE_STATE_BUFFER_DISCARDED) &&
				committed_root(surface_cache_entry(state)) == root &&
				!coalesce_budget_victim(ctx, wait)) {
			finished = false;
		}
	}
	wlr_surface_unlock_cached(root->surface, root->state.seq);
	for (i = 0; i < n; i++) {
		wlr_buffer_unlock(held[i]);
	}
	wl_array_release(&buffers);
	return finished;
}

// Hiding a surface replaces every earlier frame on it, so there is nothing to
// wait for. A client may also take a later reply as proof that it is hidden.
// Drop the frames and apply the whole queue, unless something other than
// their fences holds it: a synchronized child's update has to be there when
// its parent is shown again.
bool commit_deferral_apply_unmap(struct wlr_surface *surface) {
	struct commit_deferral_context *ctx = context_for_surface(surface, false);
	if (ctx == NULL || wl_list_empty(&surface->cached)) {
		return false;
	}
	struct wlr_surface_state *last = wl_container_of(surface->cached.prev, last, cached_state_link);
	if (!(last->committed & WLR_SURFACE_STATE_BUFFER) || last->buffer != NULL) {
		return false;
	}

	size_t n = 0;
	struct wlr_surface_state *state;
	wl_list_for_each(state, &surface->cached, cached_state_link) {
		struct surface_cache_entry *entry = surface_cache_entry(state);
		size_t waits = 0;
		struct commit_deferral *wait;
		wl_list_for_each(wait, &ctx->deferrals, link) {
			waits += wait->surface == surface && wait->cached_seq == state->seq;
		}
		if (entry->synchronized || entry->claimed || entry->failed ||
				entry->blocked_children > 0 || state->cached_state_locks != waits) {
			return false;
		}
		n += waits > 0 && state->buffer != NULL;
	}
	if (n == 0) {
		return false;
	}

	// Keep the buffers until the queue has been applied, because releasing one
	// can run compositor code. Without memory for that, the update waits.
	struct wl_array buffers;
	wl_array_init(&buffers);
	if (wl_array_add(&buffers, n * sizeof(struct wlr_buffer *)) == NULL) {
		return false;
	}
	struct wlr_buffer **held = buffers.data;
	size_t i = 0;
	wl_list_for_each(state, &surface->cached, cached_state_link) {
		if (state->cached_state_locks > 0 && state->buffer != NULL) {
			held[i++] = strip_state_buffer(surface, state);
		}
	}
	// The dropped frames may include the one that would have mapped the
	// surface. Its role still has to start over, as after any other unmap.
	surface_cache_entry(last)->unmaps_discarded = true;

	// Pin the head so that no commit listener runs while the waits are ended.
	struct wlr_surface_state *head = wl_container_of(surface->cached.next, head, cached_state_link);
	uint32_t seq = head->seq;
	head->cached_state_locks++;
	struct commit_deferral *wait, *tmp;
	wl_list_for_each_safe(wait, tmp, &ctx->deferrals, link) {
		if (wait->surface == surface) {
			coalesce_budget_victim(ctx, wait);
		}
	}
	wlr_surface_unlock_cached(surface, seq);
	// The surface may be gone.
	for (i = 0; i < n; i++) {
		wlr_buffer_unlock(held[i]);
	}
	wl_array_release(&buffers);
	return true;
}

static bool can_drop(struct commit_deferral *deferral) {
	return can_coalesce(deferral) || transaction_superseded(deferral);
}

// Debug logging is usually off, and a client that stays over a limit for
// seconds would otherwise leave no trace of why its frames went missing.
static void report_drop(struct commit_deferral_context *ctx, const char *scope) {
	ctx->unreported_drops++;
	int64_t now = get_current_time_msec();
	if (now - ctx->drops_reported_msec >= 1000) {
		wlr_log(WLR_INFO, "Commit deferral dropped %zu deferred updates, the "
			"last over the %s limit", ctx->unreported_drops, scope);
		ctx->unreported_drops = 0;
		ctx->drops_reported_msec = now;
	}
}

static bool drop_budget_victim(struct commit_deferral_context *ctx,
		struct commit_deferral *victim, const char *scope) {
	bool dropped = can_coalesce(victim) ? coalesce_budget_victim(ctx, victim) :
		drop_superseded_transaction(ctx, victim);
	if (dropped) {
		report_drop(ctx, scope);
	}
	return dropped;
}

// The update that is next in line on its surface has waited longest and
// finishes first. Dropping it while newer updates queue behind it can keep
// the surface from showing any frame for as long as the client stays behind.
static bool deferral_is_next(struct commit_deferral *deferral) {
	struct wlr_surface *surface = deferral->surface;
	struct wlr_surface_state *state = surface_find_state(surface, deferral->cached_seq);
	if (state == NULL || state->buffer == NULL) {
		return false;
	}
	if (state == &surface->pending) {
		return wl_list_empty(&surface->cached);
	}
	struct surface_cache_entry *root = committed_root(surface_cache_entry(state));
	if (root == NULL) {
		return false;
	}
	// A dropped transaction stays queued until its other locks release. It
	// shows nothing, so the update behind it is still the next one seen.
	struct wl_list *head = &root->surface->cached;
	for (struct wl_list *link = root->state.cached_state_link.prev;
			link != head; link = link->prev) {
		struct wlr_surface_state *earlier = wl_container_of(link, earlier, cached_state_link);
		struct surface_cache_entry *earlier_root = surface_cache_entry(earlier);
		if (committed_root(earlier_root) != earlier_root ||
				!transaction_shows_nothing(earlier_root)) {
			return false;
		}
	}
	return true;
}

// The attachment budgets drop the lowest order first: a queued update before
// the next in line, and an independent buffer before a whole transaction.
// Negative if the wait cannot be dropped.
static int drop_order(struct commit_deferral *deferral) {
	bool transaction = !can_coalesce(deferral);
	if (transaction && !transaction_superseded(deferral)) {
		return -1;
	}
	return 2 * deferral_is_next(deferral) + transaction;
}

static struct commit_deferral *commit_deferral_pick_victim(
		struct commit_deferral_context *ctx, struct wlr_surface *surface,
		struct wl_client *client, const char **reason) {
	struct commit_deferral_usage usage;
	commit_deferral_measure(ctx, surface, client, &usage);

	bool over_surface = usage.surface_count > COMMIT_DEFERRAL_MAX_OUTSTANDING;
	bool over_client = usage.client_bytes > COMMIT_DEFERRAL_MAX_CLIENT_BYTES ||
		usage.client_fds > COMMIT_DEFERRAL_MAX_CLIENT_FDS;
	bool over_total = usage.total_bytes > COMMIT_DEFERRAL_MAX_TOTAL_BYTES ||
		usage.total_fds > COMMIT_DEFERRAL_MAX_TOTAL_FDS;
	if (!over_surface && !over_client && !over_total) {
		return NULL;
	}

	*reason = over_surface ? "surface" : over_client ? "client" : "compositor";
	struct commit_deferral *victim = NULL;
	int victim_order = 0;
	struct commit_deferral *deferral;
	wl_list_for_each(deferral, &ctx->deferrals, link) {
		if ((over_surface && deferral->surface != surface) ||
				(over_client && deferral->client != client)) {
			continue;
		}
		int order = drop_order(deferral);
		if (order >= 0 && (victim == NULL || order < victim_order)) {
			victim = deferral;
			victim_order = order;
		}
	}
	return victim;
}

// --- deferral-induced cached-state counts ------------------------------------
//
// WHAT IS BOUNDED, AND WHAT IS NOT. Deferral does not change what a client can
// put into one cached surface state: frame callbacks, presentation feedback,
// damage and opaque regions, synced payloads, and the SHM pool behind a tiny
// buffer are all attachable to a commit whether this series is enabled or not.
// What deferral changes is HOW MANY cached states exist — upstream applies a
// commit and frees its state, while a held surface caches it and the state
// persists.
//
// So the guarantee here is a bound on the deferral-induced cached-state COUNT,
// and therefore on the multiplicative amplification of upstream's per-state
// exposure. It is deliberately NOT a claim that bytes or file descriptors are
// absolutely bounded; that claim would be false, and two earlier attempts at
// this went badly wrong by believing it. Upstream caps none of this: a client
// can create a synchronized sub-surface, commit it, never commit the parent,
// and queue cached states without limit in stock wlroots.
//
// A committed transaction blocked by a live fence contributes one charge per
// member. Applying or destroying an update returns its charge.
struct commit_deferral_client_count {
	struct wl_list link; // commit_deferral_context.client_counts
	struct commit_deferral_context *ctx;
	struct wl_client *client;
	size_t count;
	struct wl_listener client_destroy;
};

// Each charged update belongs to its surface ledger until it applies or is
// destroyed. The display owns the client balances and the list of surfaces
// currently over their individual limit.
struct commit_deferral_surface_count {
	struct wlr_addon addon;
	struct wl_list link; // commit_deferral_context.surface_counts
	struct wl_list over_limit_link;
	struct wl_list states; // surface_cache_entry.charge_link
	size_t count;
	struct commit_deferral_context *ctx;
	struct wl_client *client;
	struct wlr_surface *surface;
};

static void commit_deferral_client_sub(struct commit_deferral_context *ctx,
	struct wl_client *client, size_t n);

static void surface_count_destroy(struct wlr_addon *addon) {
	struct commit_deferral_surface_count *counts =
		wl_container_of(addon, counts, addon);

	// wlr_addon_set_finish() runs BEFORE surface_handle_resource_destroy()
	// destroys the cached states, so this is normally where a dying surface's
	// charges are credited. Doing it here rather than leaving it to the later
	// per-state credits is what keeps a destroyed surface from stranding a
	// phantom charge against its client and the compositor forever.
	if (counts->ctx != NULL) {
		struct commit_deferral_context *ctx = counts->ctx;
		size_t n = counts->count;
		commit_deferral_client_sub(ctx, counts->client, n);
		// Same shape as commit_deferral_client_sub(): saturating in release,
		// loud under !NDEBUG so a leak fails the test suite instead of
		// silently tightening enforcement.
		assert(n <= ctx->total_cached_count);
		ctx->total_cached_count =
			n > ctx->total_cached_count ? 0 : ctx->total_cached_count - n;
	}

	while (!wl_list_empty(&counts->states)) {
		struct surface_cache_entry *state = wl_container_of(counts->states.next, state, charge_link);
		wl_list_remove(&state->charge_link);
		wl_list_init(&state->charge_link);
		wl_list_remove(&state->blocker_link);
		wl_list_init(&state->blocker_link);
	}
	wl_list_remove(&counts->over_limit_link);
	wl_list_remove(&counts->link);
	wlr_addon_finish(&counts->addon);
	free(counts);
}

static const struct wlr_addon_interface surface_count_impl = {
	.name = "commit_deferral_cached_counts",
	.destroy = surface_count_destroy,
};

static struct commit_deferral_surface_count *surface_counts_get(
		struct wlr_surface *surface) {
	struct wlr_addon *addon =
		wlr_addon_find(&surface->addons, surface, &surface_count_impl);
	if (addon == NULL) {
		return NULL;
	}
	struct commit_deferral_surface_count *counts;
	return wl_container_of(addon, counts, addon);
}

static size_t surface_counts_n(struct commit_deferral_surface_count *counts) {
	return counts == NULL ? 0 : counts->count;
}

static bool deferral_affects(struct commit_deferral *deferral,
		struct commit_deferral_surface_count *counts) {
	struct surface_cache_entry *entry;
	wl_list_for_each_reverse(entry, &counts->states, charge_link) {
		struct surface_cache_entry *root = committed_root(entry);
		if (root != NULL && deferral_blocks(deferral, root)) {
			return true;
		}
	}
	return false;
}

static struct commit_deferral *commit_deferral_oldest_affecting(struct wlr_surface *surface,
		bool droppable_only) {
	struct commit_deferral_surface_count *counts = surface_counts_get(surface);
	if (counts == NULL || counts->ctx == NULL) {
		return NULL;
	}
	for (int pass = 0; pass < (droppable_only ? 2 : 1); pass++) {
		struct commit_deferral *deferral;
		wl_list_for_each(deferral, &counts->ctx->deferrals, link) {
			if (!deferral_affects(deferral, counts)) {
				continue;
			}
			if (!droppable_only || (pass == 0 ? can_coalesce(deferral) :
					transaction_superseded(deferral))) {
				return deferral;
			}
		}
	}
	return NULL;
}

static struct commit_deferral_client_count *client_counts_find(
		struct commit_deferral_context *ctx, struct wl_client *client) {
	struct commit_deferral_client_count *entry;
	wl_list_for_each(entry, &ctx->client_counts, link) {
		if (entry->client == client) {
			return entry;
		}
	}
	return NULL;
}

// Registered on the client's LATE destroy signal, which libwayland emits after
// every resource of the client has been destroyed. By then each per-surface
// record has already credited its charges through surface_count_destroy(), so
// anything still on the books here is a leak, not a live charge. Drop it rather
// than let a freed wl_client * stay a lookup key that a later client can be
// allocated on top of. (The EARLY destroy signal would be wrong: it fires
// before resource teardown, while the charges are still live, and dropping the
// entry then would double-credit total_cached_count.)
static void handle_count_client_destroy(struct wl_listener *listener, void *data) {
	struct commit_deferral_client_count *entry =
		wl_container_of(listener, entry, client_destroy);
	struct commit_deferral_context *ctx = entry->ctx;
	if (ctx->total_cached_count >= entry->count) {
		ctx->total_cached_count -= entry->count;
	} else {
		ctx->total_cached_count = 0;
	}
	wl_list_remove(&entry->client_destroy.link);
	wl_list_remove(&entry->link);
	free(entry);
}

static void commit_deferral_client_sub(struct commit_deferral_context *ctx,
		struct wl_client *client, size_t n) {
	if (client == NULL || n == 0) {
		return;
	}
	struct commit_deferral_client_count *entry = client_counts_find(ctx, client);
	if (entry == NULL) {
		return;
	}
	// A credit larger than the balance is a ledger leak. Saturate in release
	// builds -- enforcement only ever gets more eager when a credit is missed --
	// but fail the test suite loudly.
	assert(n <= entry->count);
	entry->count = n > entry->count ? 0 : entry->count - n;
	if (entry->count == 0) {
		wl_list_remove(&entry->client_destroy.link);
		wl_list_remove(&entry->link);
		free(entry);
	}
}

static size_t commit_deferral_client_get(struct commit_deferral_context *ctx,
		struct wl_client *client) {
	if (ctx == NULL) {
		return 0;
	}
	struct commit_deferral_client_count *entry = client_counts_find(ctx, client);
	return entry == NULL ? 0 : entry->count;
}

static void charge_to_blocker(struct surface_cache_entry *state, struct commit_deferral *blocker) {
	wl_list_remove(&state->blocker_link);
	wl_list_insert(&blocker->charged_states, &state->blocker_link);
}

static bool count_cached_state(struct commit_deferral *blocker, struct surface_cache_entry *state) {
	if (!wl_list_empty(&state->charge_link)) {
		charge_to_blocker(state, blocker);
		return true;
	}
	struct commit_deferral_context *ctx = blocker->ctx;
	struct wlr_surface *surface = state->surface;
	struct commit_deferral_surface_count *counts = surface_counts_get(surface);
	if (counts == NULL) {
		counts = calloc(1, sizeof(*counts));
		if (counts == NULL) {
			return false;
		}
		counts->ctx = ctx;
		counts->surface = surface;
		counts->client = surface->resource != NULL ?
			wl_resource_get_client(surface->resource) : NULL;
		wl_list_init(&counts->states);
		wl_list_init(&counts->over_limit_link);
		wl_list_insert(&ctx->surface_counts, &counts->link);
		wlr_addon_init(&counts->addon, &surface->addons, surface, &surface_count_impl);
	}

	if (counts->client != NULL) {
		struct commit_deferral_client_count *entry = client_counts_find(ctx, counts->client);
		if (entry == NULL) {
			entry = calloc(1, sizeof(*entry));
			if (entry == NULL) {
				if (counts->count == 0) {
					surface_count_destroy(&counts->addon);
				}
				return false;
			}
			entry->ctx = ctx;
			entry->client = counts->client;
			entry->client_destroy.notify = handle_count_client_destroy;
			wl_client_add_destroy_late_listener(counts->client, &entry->client_destroy);
			wl_list_insert(&ctx->client_counts, &entry->link);
		}
		entry->count++;
	}

	wl_list_insert(counts->states.prev, &state->charge_link);
	charge_to_blocker(state, blocker);
	if (++counts->count == COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE + 1) {
		wl_list_insert(ctx->over_limit_surfaces.prev, &counts->over_limit_link);
	}
	ctx->total_cached_count++;
	return true;
}

static struct commit_deferral *oldest_blocking_update(struct commit_deferral_context *ctx,
		struct surface_cache_entry *root) {
	struct commit_deferral *deferral;
	wl_list_for_each(deferral, &ctx->deferrals, link) {
		if (deferral_blocks(deferral, root)) {
			return deferral;
		}
	}
	return NULL;
}

// Only an independently committed update can apply. When a parent claims
// a previously synchronized batch, account for every member on its own surface.
void commit_deferral_count_cached(struct wlr_surface *surface,
		struct wlr_surface_state *state) {
	struct surface_cache_entry *root = surface_cache_entry(state);
	if (root->synchronized || !commit_fence_deferral_enabled()) {
		return;
	}
	struct commit_deferral_context *ctx = context_for_surface(surface, false);
	if (ctx == NULL) {
		return;
	}
	struct commit_deferral *blocker = oldest_blocking_update(ctx, root);
	if (blocker == NULL && wl_list_empty(&root->charge_link)) {
		return;
	}
	for (struct surface_cache_entry *entry = root; entry != NULL;
			entry = transaction_next(root, entry)) {
		if (blocker == NULL) {
			commit_deferral_uncount_cached(entry->surface, &entry->state);
		} else if (!count_cached_state(blocker, entry) && wl_list_empty(&blocker->uncounted_link)) {
			// Retire the wait once commit listeners can run safely.
			wl_list_insert(ctx->uncounted_waits.prev, &blocker->uncounted_link);
		}
	}
}

void commit_deferral_uncount_cached(struct wlr_surface *surface,
		struct wlr_surface_state *state) {
	struct surface_cache_entry *entry = surface_cache_entry(state);
	if (wl_list_empty(&entry->charge_link)) {
		return;
	}
	struct commit_deferral_surface_count *counts = surface_counts_get(surface);
	assert(counts != NULL && counts->count > 0);
	wl_list_remove(&entry->charge_link);
	wl_list_init(&entry->charge_link);
	wl_list_remove(&entry->blocker_link);
	wl_list_init(&entry->blocker_link);
	if (counts->count-- == COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE + 1) {
		wl_list_remove(&counts->over_limit_link);
		wl_list_init(&counts->over_limit_link);
	}
	if (counts->ctx != NULL) {
		commit_deferral_client_sub(counts->ctx, counts->client, 1);
		assert(counts->ctx->total_cached_count > 0);
		counts->ctx->total_cached_count--;
	}
	if (counts->count == 0) {
		surface_count_destroy(&counts->addon);
	}
}

struct commit_deferral_context *commit_deferral_collect_detaching_charges(
		struct wlr_surface *surface, struct wl_list *charges) {
	struct commit_deferral_context *ctx = context_for_surface(surface, false);
	if (ctx == NULL || ctx->total_cached_count == 0) {
		return NULL;
	}
	// All claims cross to the same parent in FIFO order. A wait using any of
	// these edges must block the last such parent update before detachment.
	struct wlr_surface_state *state;
	wl_list_for_each_reverse(state, &surface->cached, cached_state_link) {
		struct surface_cache_entry *parent = surface_cache_entry(state)->parent;
		if (parent == NULL) {
			continue;
		}
		struct commit_deferral *wait;
		wl_list_for_each(wait, &ctx->deferrals, link) {
			if (!wl_list_empty(&wait->charged_states) && deferral_blocks(wait, parent)) {
				wl_list_insert_list(charges, &wait->charged_states);
				wl_list_init(&wait->charged_states);
			}
		}
		break;
	}
	return ctx;
}

// A compositor lock can keep updates cached after a fence or dependency goes
// away. Reassign their charges to remaining blockers or return them.
void commit_deferral_reassign_charges(struct commit_deferral_context *ctx,
		struct wl_list *charges) {
	while (!wl_list_empty(charges)) {
		struct surface_cache_entry *entry =
			wl_container_of(charges->next, entry, blocker_link);
		struct surface_cache_entry *root = committed_root(entry);
		struct commit_deferral *other = NULL;
		if (ctx != NULL && root != NULL) {
			other = oldest_blocking_update(ctx, root);
		}
		if (other != NULL) {
			charge_to_blocker(entry, other);
		} else {
			commit_deferral_uncount_cached(entry->surface, &entry->state);
		}
	}
}

static void surface_counts_drop(struct wlr_surface *surface) {
	struct commit_deferral_surface_count *counts = surface_counts_get(surface);
	if (counts != NULL) {
		surface_count_destroy(&counts->addon);
	}
}

size_t commit_deferral_cached_count(struct wlr_surface *surface) {
	return surface_counts_n(surface_counts_get(surface));
}

size_t commit_deferral_total_cached(struct wl_display *display) {
	struct commit_deferral_context *ctx = context_find(display);
	return ctx == NULL ? 0 : ctx->total_cached_count;
}

bool commit_deferral_client_counts_empty(struct wl_display *display) {
	struct commit_deferral_context *ctx = context_find(display);
	return ctx == NULL || wl_list_empty(&ctx->client_counts);
}

// The context's teardown, on display destroy. wl_display_destroy_clients()
// normally precedes wl_display_destroy(), and by then every surface is gone,
// every deferral finished (their owners finish on surface destroy), every
// per-surface record credited and freed, and every client entry emptied — so
// all three lists below are normally already empty. The walks are for the
// compositor that skips destroy_clients(): detach rather than free what other
// owners still hold, so their eventual teardown is a harmless no-op instead of
// a use-after-free.
static void context_handle_display_destroy(struct wl_listener *listener,
		void *data) {
	struct commit_deferral_context *ctx =
		wl_container_of(listener, ctx, display_destroy);

	struct commit_deferral *deferral, *dtmp;
	wl_list_for_each_safe(deferral, dtmp, &ctx->deferrals, link) {
		wl_list_remove(&deferral->link);
		wl_list_init(&deferral->link);
		wl_list_remove(&deferral->uncounted_link);
		wl_list_init(&deferral->uncounted_link);
		deferral->ctx = NULL;
	}

	struct commit_deferral_surface_count *counts, *ctmp;
	wl_list_for_each_safe(counts, ctmp, &ctx->surface_counts, link) {
		wl_list_remove(&counts->link);
		wl_list_init(&counts->link);
		wl_list_remove(&counts->over_limit_link);
		wl_list_init(&counts->over_limit_link);
		counts->ctx = NULL;
	}

	struct commit_deferral_client_count *entry, *etmp;
	wl_list_for_each_safe(entry, etmp, &ctx->client_counts, link) {
		wl_list_remove(&entry->client_destroy.link);
		wl_list_remove(&entry->link);
		free(entry);
	}

	wl_list_remove(&ctx->display_destroy.link);
	free(ctx);
}

// Watches the objects the enforcement loop reads between coalesces, since each
// one applies commits and can destroy any of them.
struct enforce_guard {
	struct wl_listener surface_destroy;
	struct wl_listener client_destroy;
	bool gone;
};

static void handle_enforce_surface_destroy(struct wl_listener *listener,
		void *data) {
	struct enforce_guard *guard =
		wl_container_of(listener, guard, surface_destroy);
	guard->gone = true;
	wl_list_remove(&guard->surface_destroy.link);
	wl_list_init(&guard->surface_destroy.link);
}

static void handle_enforce_client_destroy(struct wl_listener *listener,
		void *data) {
	struct enforce_guard *guard =
		wl_container_of(listener, guard, client_destroy);
	guard->gone = true;
	wl_list_remove(&guard->client_destroy.link);
	wl_list_init(&guard->client_destroy.link);
}

// The client with the most deferral-induced cached states, for global pressure.
// Reclaiming from the largest contributor first is what stops several small
// connections filling the global budget and making a healthy client's newest
// frame the one that always gets dropped.
static struct wl_client *largest_contributing_client(
		struct commit_deferral_context *ctx) {
	struct wl_client *worst = NULL;
	size_t worst_count = 0;
	struct commit_deferral_client_count *entry;
	wl_list_for_each(entry, &ctx->client_counts, link) {
		if (entry->count > worst_count) {
			worst_count = entry->count;
			worst = entry->client;
		}
	}
	return worst;
}

// Prefer a wait whose buffer can be discarded. Keep the oldest protected
// wait so the caller can distinguish an atomic limit from a stale charge.
static struct commit_deferral *oldest_budget_wait(struct commit_deferral_context *ctx,
		struct wl_client *client) {
	struct commit_deferral *oldest = NULL;
	struct commit_deferral *deferral;
	wl_list_for_each(deferral, &ctx->deferrals, link) {
		if (client != NULL && deferral->client != client) {
			continue;
		}
		if (can_coalesce(deferral)) {
			return deferral;
		}
		if (oldest == NULL) {
			oldest = deferral;
		}
	}
	wl_list_for_each(deferral, &ctx->deferrals, link) {
		if ((client == NULL || deferral->client == client) &&
				transaction_superseded(deferral)) {
			return deferral;
		}
	}
	return oldest;
}

// The limits only disconnect a client whose synchronized update cannot be
// dropped. Record what was held, because the client's log shows no more than
// an error code.
static void post_budget_error(struct commit_deferral_context *ctx,
		struct wlr_surface *surface, struct wl_client *client, const char *scope) {
	if (!client_accepts_errors(client)) {
		return;
	}
	struct commit_deferral_usage usage;
	commit_deferral_measure(ctx, surface, client, &usage);
	wlr_log(WLR_ERROR, "Commit deferral %s limit reached with no update to drop: "
		"%zu waits on the surface, %zu bytes and %zu fds for the client, "
		"%zu bytes and %zu fds in total; cached updates: %zu on the surface, "
		"%zu for the client, %zu in total", scope, usage.surface_count,
		usage.client_bytes, usage.client_fds, usage.total_bytes, usage.total_fds,
		commit_deferral_cached_count(surface), commit_deferral_client_get(ctx, client),
		ctx->total_cached_count);
	commit_deferral_post_client_error(client, "Cannot retain a synchronized "
		"surface update within the %s commit deferral limit", scope);
}

void commit_deferral_enforce_cached_counts(struct wlr_surface *surface,
		struct wl_client *client) {
	if (!commit_fence_deferral_enabled()) {
		return;
	}
	// No context means no deferral was ever started on this display: nothing
	// registered, nothing charged, nothing to enforce. The context outlives
	// this call — it dies with the display, and a coalesce cannot destroy the
	// display — so holding it across the loop below is safe.
	struct commit_deferral_context *ctx = context_for_surface(surface, false);
	if (ctx == NULL) {
		return;
	}

	struct enforce_guard guard = {0};
	guard.surface_destroy.notify = handle_enforce_surface_destroy;
	guard.client_destroy.notify = handle_enforce_client_destroy;
	wl_signal_add(&surface->events.destroy, &guard.surface_destroy);
	if (client != NULL) {
		wl_client_add_destroy_listener(client, &guard.client_destroy);
	} else {
		wl_list_init(&guard.client_destroy.link);
	}

	while (!guard.gone) {
		const char *scope = NULL;
		struct commit_deferral *victim = commit_deferral_pick_victim(ctx, surface, client, &scope);
		if (scope != NULL && apply_ready_wait(ctx)) {
			continue;
		}
		if (victim == NULL) {
			if (scope != NULL) {
				post_budget_error(ctx, surface, client, scope);
				goto out;
			}
			break;
		}
		wlr_log(WLR_DEBUG, "Commit deferral over %s budget, selected a deferred "
			"buffer (%zu bytes, %zu fds)", scope, victim->cost.bytes, victim->cost.fds);
		if (!drop_budget_victim(ctx, victim, scope)) {
			goto out;
		}
	}
	if (guard.gone) {
		goto out;
	}

	while (!guard.gone) {
		if (!wl_list_empty(&ctx->uncounted_waits)) {
			struct commit_deferral *wait = wl_container_of(ctx->uncounted_waits.next,
				wait, uncounted_link);
			if (apply_ready_wait(ctx)) {
				continue;
			}
			if (can_coalesce(wait)) {
				if (!coalesce_budget_victim(ctx, wait)) {
					break;
				}
			} else {
				wl_list_remove(&wait->uncounted_link);
				wl_list_init(&wait->uncounted_link);
				if (client_accepts_errors(wait->client)) {
					wlr_log(WLR_ERROR, "Disconnecting a client: no memory to "
						"count its deferred surface updates");
					wl_client_post_no_memory(wait->client);
				}
			}
			continue;
		}
		// A surface nothing of ours is holding any more is not carrying
		// deferral-induced states, whatever it was charged earlier. Give those
		// charges back before measuring, or the counters drift upward forever
		// and every later deferral on this surface is coalesced on arrival —
		// permanent frame loss on a client that has done nothing wrong, paying
		// for memory this module neither caused nor can release.
		if (surface_counts_get(surface) != NULL &&
				commit_deferral_oldest_affecting(surface, false) == NULL) {
			surface_counts_drop(surface);
		}

		// Measured from scratch every round: a coalesce applies commits and
		// runs arbitrary compositor code, so nothing measured before it can be
		// trusted afterwards, and no pointer to a deferral may be held across
		// it.
		struct commit_deferral_surface_count *over = NULL;
		if (!wl_list_empty(&ctx->over_limit_surfaces)) {
			over = wl_container_of(ctx->over_limit_surfaces.next, over, over_limit_link);
		}
		size_t surface_n = surface_counts_n(over);
		size_t client_n = commit_deferral_client_get(ctx, client);

		bool over_surface = surface_n > COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE;
		bool over_client = client_n > COMMIT_DEFERRAL_MAX_CACHED_PER_CLIENT;
		bool over_total =
			ctx->total_cached_count > COMMIT_DEFERRAL_MAX_CACHED_TOTAL;
		if (!over_surface && !over_client && !over_total) {
			break;
		}
		if (apply_ready_wait(ctx)) {
			continue;
		}

		struct commit_deferral *victim = NULL;
		const char *scope = NULL;
		struct wl_client *responsible = client;
		if (over_surface) {
			scope = "surface";
			responsible = over->client;
			victim = commit_deferral_oldest_affecting(over->surface, true);
			if (victim == NULL) {
				victim = commit_deferral_oldest_affecting(over->surface, false);
				if (victim == NULL) {
					surface_counts_drop(over->surface);
					continue;
				}
			}
		} else if (over_client) {
			scope = "client";
			victim = oldest_budget_wait(ctx, client);
		}
		if (victim == NULL && over_total) {
			scope = "compositor";
			victim = oldest_budget_wait(ctx, largest_contributing_client(ctx));
			if (victim == NULL || !can_drop(victim)) {
				victim = oldest_budget_wait(ctx, NULL);
			}
		}
		if (victim == NULL) {
			break;
		}
		if (!can_drop(victim)) {
			// A failed request cannot make another connection pay for its
			// synchronized update while its own resources await teardown.
			if (over_surface) {
				wl_list_remove(&over->over_limit_link);
				wl_list_init(&over->over_limit_link);
			}
			post_budget_error(ctx, over_surface ? over->surface : surface, responsible, scope);
			if (responsible != client) {
				continue;
			}
			break;
		}

		wlr_log(WLR_DEBUG, "Deferral-induced cached states over the %s bound "
			"(surface %zu, client %zu, total %zu); coalescing the oldest "
			"deferred commit responsible", scope, surface_n, client_n,
			ctx->total_cached_count);

		if (!drop_budget_victim(ctx, victim, scope)) {
			break;
		}
	}

out:
	wl_list_remove(&guard.surface_destroy.link);
	wl_list_remove(&guard.client_destroy.link);
}

void commit_deferral_start(struct commit_deferral *deferral,
		struct wlr_surface *surface, uint32_t cached_seq,
		struct commit_deferral_cost cost,
		void (*apply_if_ready)(struct commit_deferral *deferral),
		void (*coalesce)(struct commit_deferral *deferral)) {
	deferral->surface = surface;
	deferral->client = surface->resource != NULL ?
		wl_resource_get_client(surface->resource) : NULL;
	deferral->cached_seq = cached_seq;
	deferral->cost = cost;
	deferral->apply_if_ready = apply_if_ready;
	deferral->coalesce = coalesce;

	deferral->ctx = context_for_surface(surface, true);
	if (deferral->ctx == NULL) {
		wlr_log(WLR_ERROR, "Failed to allocate the commit deferral context");
		// Only the owner's pending lock exists here. Discarding releases it
		// without applying a cached state, and closes the fence descriptors.
		coalesce(deferral);
		return;
	}

	struct wlr_surface_output *surface_output;
	wl_list_for_each(surface_output, &surface->current_outputs, link) {
		struct wlr_output *output = surface_output->output;

		struct commit_deferral_output *entry = calloc(1, sizeof(*entry));
		if (entry == NULL) {
			wlr_log(WLR_ERROR, "Allocation failed, deferred commit will not "
				"join repaints early on output %s", output->name);
			break;
		}
		entry->deferral = deferral;

		// Deliberately not wl_signal_add(): this listener has to run *before*
		// the compositor's own frame handler, so that a commit whose fences
		// have signaled since the last dispatch joins the repaint that handler
		// is about to start instead of waiting for the next one. wl_signal_add()
		// appends, and the compositor registers its frame listener when the
		// output is created — long before any client surface exists — so
		// appending would place this after it. Prepending is plain wl_list
		// usage, and is what wl_signal_add() does minus the position.
		//
		// This is an ordering contract libwayland does not promise, and it is
		// accepted knowingly: a wl_signal *is* its listener list, removal from
		// inside wl_signal_emit_mutable() is supported, and the entire cost of
		// libwayland ever changing its mind is that an early apply lands one
		// refresh later than it could have. Nothing here is load-bearing.
		//
		// Note also what this listener may and may not do: it applies a commit
		// that is *already* ready, i.e. a commit the fence handler would have
		// applied a moment later anyway. It never applies one that is not, so
		// it cannot run compositor code on behalf of a client that is still
		// mid-frame, and on the starvation path it does nothing at all.
		entry->frame.notify = handle_output_frame;
		wl_list_insert(&output->events.frame.listener_list, &entry->frame.link);

		entry->output_destroy.notify = handle_output_destroy;
		wl_signal_add(&output->events.destroy, &entry->output_destroy);

		wl_list_insert(&deferral->outputs, &entry->link);
	}

	// Surfaces on no output get no early-apply hook, which costs nothing:
	// nothing is displaying them, so there is no repaint to join.

	wl_list_insert(deferral->ctx->deferrals.prev, &deferral->link);

	// Budget enforcement is deliberately NOT run here. It coalesces someone's
	// commit, which applies it and emits commit listeners — arbitrary compositor
	// code that can destroy the surface being committed. This function is
	// reached from two different points in the commit pipeline: the implicit
	// path calls it from surface_handle_commit() directly, but the explicit-sync
	// path calls it from inside wl_signal_emit_mutable(&events.client_commit),
	// where destroying the surface trips wlr_surface's own assertion that the
	// signal has no listeners left, and where no caller has a survival result to
	// act on.
	//
	// commit_deferral_enforce_cached_counts() runs it instead: same commit, a
	// later step, and it already installs surface and client destroy guards. A
	// deferral always locks the pending state, so the commit is always cached
	// and that step is always reached.
}

void commit_deferral_finish(struct commit_deferral *deferral,
		struct wlr_surface *surface, uint32_t cached_seq) {
	// Unregister first, so that nothing below can re-enter through an output
	// frame hook or the budget walk.
	wl_list_remove(&deferral->link);
	wl_list_init(&deferral->link);
	wl_list_remove(&deferral->uncounted_link);
	wl_list_init(&deferral->uncounted_link);
	commit_deferral_reassign_charges(deferral->ctx, &deferral->charged_states);
	if (deferral->ctx != NULL) {
		deferral->ctx->generation++;
		deferral->ctx = NULL;
	}

	struct commit_deferral_output *entry, *tmp;
	wl_list_for_each_safe(entry, tmp, &deferral->outputs, link) {
		commit_deferral_output_destroy(entry);
	}

	wlr_surface_unlock_cached(surface, cached_seq);
}

// Deferral of commits carrying a dmabuf with outstanding implicit fences.
struct surface_implicit_sync_waiter {
	struct wlr_surface *surface;
	uint32_t cached_seq;
	size_t remaining;
	int fds[WLR_DMABUF_MAX_PLANES];
	struct wl_event_source *sources[WLR_DMABUF_MAX_PLANES];
	struct commit_deferral deferral;
	bool destroying;
	struct wl_listener surface_destroy;
};

static void surface_implicit_sync_waiter_destroy(
		struct surface_implicit_sync_waiter *waiter) {
	if (waiter == NULL) {
		return;
	}
	if (waiter->destroying) {
		// commit_deferral_finish() below applies the commit, which runs
		// compositor code; if that destroys the surface our destroy listener
		// re-enters here. Everything is already detached by then.
		return;
	}
	waiter->destroying = true;

	// Detach every way back into this waiter *before* unlocking, for the same
	// reason.
	wl_list_remove(&waiter->surface_destroy.link);
	for (size_t i = 0; i < WLR_DMABUF_MAX_PLANES; i++) {
		if (waiter->sources[i] != NULL) {
			wl_event_source_remove(waiter->sources[i]);
			waiter->sources[i] = NULL;
			close(waiter->fds[i]);
		}
	}

	// Releasing this update can make its entire transaction runnable.
	commit_deferral_finish(&waiter->deferral, waiter->surface,
		waiter->cached_seq);
	free(waiter);
}

// Give up on this commit's buffer and let the rest of its state apply. Used
// for every fail-closed path once a waiter exists; the deferred state is
// identified by seq, so it does not matter whether it is still the pending
// state or has since been cached.
static void surface_implicit_sync_waiter_drop_buffer(
		struct surface_implicit_sync_waiter *waiter) {
	struct wlr_buffer *buffer = commit_deferral_take_discarded_buffer(
		waiter->surface, waiter->cached_seq);
	surface_implicit_sync_waiter_destroy(waiter);
	wlr_buffer_unlock(buffer);
}

// Readability means that the fence has completed. Linux also reports POLLIN
// for a fence completed with a GPU error. This check establishes readiness;
// it cannot determine whether rendering produced valid pixels.
static bool sync_file_signalled(int fd, bool *error) {
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int ret = poll(&pfd, 1, 0);
	if (ret < 0) {
		*error = true;
		return false;
	}
	if (ret == 0) {
		return false;
	}
	if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
		*error = true;
		return false;
	}
	return (pfd.revents & POLLIN) != 0;
}

// True when every sync file this waiter still holds has signalled.
static bool surface_implicit_sync_waiter_ready(
		struct surface_implicit_sync_waiter *waiter, bool *error) {
	for (size_t i = 0; i < WLR_DMABUF_MAX_PLANES; i++) {
		if (waiter->sources[i] == NULL) {
			continue;
		}
		if (!sync_file_signalled(waiter->fds[i], error)) {
			return false;
		}
	}
	return true;
}

static int implicit_sync_handle_sync_file_ready(int fd, uint32_t mask,
		void *data) {
	struct surface_implicit_sync_waiter *waiter = data;

	// The event only says the fd woke up. Whether the fence signalled is a
	// separate question, and the answer is not "yes" merely because the event
	// loop called us: WL_EVENT_ERROR and WL_EVENT_HANGUP arrive here too.
	bool error = (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) != 0;
	if (!error && !sync_file_signalled(fd, &error)) {
		// Level-triggered readability that poll() then disagrees with cannot
		// happen for a sync file. Treat it as an unreadable fence rather than
		// leaving a source armed that would wake us forever.
		error = true;
	}

	// Retire this fd either way.
	for (size_t i = 0; i < WLR_DMABUF_MAX_PLANES; i++) {
		if (waiter->sources[i] != NULL && waiter->fds[i] == fd) {
			wl_event_source_remove(waiter->sources[i]);
			waiter->sources[i] = NULL;
			close(fd);
			waiter->deferral.cost.fds -= COMMIT_DEFERRAL_FDS_PER_WATCH;
			break;
		}
	}

	if (error) {
		wlr_log(WLR_ERROR, "Sync file for a deferred commit reported an error "
			"instead of signalling; dropping the buffer (surface %p)",
			(void *)waiter->surface);
		surface_implicit_sync_waiter_drop_buffer(waiter);
		return 0;
	}

	assert(waiter->remaining > 0);
	if (--waiter->remaining == 0) {
		surface_implicit_sync_waiter_destroy(waiter);
	}
	return 0;
}

static void implicit_sync_handle_surface_destroy(struct wl_listener *listener,
		void *data) {
	struct surface_implicit_sync_waiter *waiter =
		wl_container_of(listener, waiter, surface_destroy);

	// Drop the buffer rather than simply finishing. Finishing releases the
	// cached-state locks, which applies the commit — and the fences have not
	// signalled, so that is the one thing this must never do. The surface being
	// on its way out is not an excuse: wlr_surface.events.destroy has no
	// ordering guarantee, so whether a scene node has already detached and
	// stopped looking at this surface's current buffer is luck, and luck is not
	// an invariant. Without the buffer there is no fence left to inherit and
	// the remainder applies harmlessly.
	surface_implicit_sync_waiter_drop_buffer(waiter);
}

// A repaint is about to start on an output this surface is on. If the buffer's
// fences have signalled since the last dispatch, apply now so the new content
// joins this repaint instead of the next one; the readable sync files would
// have woken us a moment later regardless. If any is still unsignaled, keep
// deferring — applying here would put the client's unfinished GPU work back
// into the render pass that is about to be submitted.
static void implicit_sync_apply_if_ready(struct commit_deferral *deferral) {
	struct surface_implicit_sync_waiter *waiter =
		wl_container_of(deferral, waiter, deferral);
	bool error = false;
	if (!surface_implicit_sync_waiter_ready(waiter, &error)) {
		if (error) {
			surface_implicit_sync_waiter_drop_buffer(waiter);
		}
		return;
	}
	surface_implicit_sync_waiter_destroy(waiter);
}

// This commit is over one of the deferral budgets. Drop its buffer; the rest
// of its state then applies as an ordinary bufferless commit. The unsignaled
// fences belong to the dmabuf, so letting go of the buffer is exactly what
// makes applying the remainder safe.
static void implicit_sync_coalesce(struct commit_deferral *deferral) {
	struct surface_implicit_sync_waiter *waiter =
		wl_container_of(deferral, waiter, deferral);
	surface_implicit_sync_waiter_drop_buffer(waiter);
}

void commit_deferral_defer_pending_on_fences(struct wlr_surface *surface,
		struct wl_event_loop *loop, int *fds, size_t n, size_t bytes) {
	assert(n > 0 && n <= WLR_DMABUF_MAX_PLANES);

	struct surface_implicit_sync_waiter *waiter = calloc(1, sizeof(*waiter));
	if (waiter == NULL) {
		goto fail_closed;
	}
	commit_deferral_init(&waiter->deferral);

	for (size_t i = 0; i < n; i++) {
		waiter->sources[i] = wl_event_loop_add_fd(loop, fds[i],
			WL_EVENT_READABLE, implicit_sync_handle_sync_file_ready, waiter);
		if (waiter->sources[i] == NULL) {
			for (size_t j = 0; j < i; j++) {
				wl_event_source_remove(waiter->sources[j]);
			}
			free(waiter);
			waiter = NULL;
			goto fail_closed;
		}
		waiter->fds[i] = fds[i];
	}

	waiter->surface = surface;
	waiter->remaining = n;
	waiter->cached_seq = wlr_surface_lock_pending(surface);
	waiter->surface_destroy.notify = implicit_sync_handle_surface_destroy;
	wl_signal_add(&surface->events.destroy, &waiter->surface_destroy);

	// Last: this may coalesce a deferral of the same surface or client —
	// including this one — which applies that commit. Everything this waiter
	// owns has to be in place before that can run, and nothing may touch
	// `waiter` afterwards.
	commit_deferral_start(&waiter->deferral, surface, waiter->cached_seq,
		(struct commit_deferral_cost){
			.bytes = bytes,
			.fds = n * COMMIT_DEFERRAL_FDS_PER_WATCH,
		}, implicit_sync_apply_if_ready, implicit_sync_coalesce);
	return;

fail_closed:
	// No waiter, so nothing will ever tell us these fences signalled. The
	// commit must not go on to the renderer carrying them.
	for (size_t i = 0; i < n; i++) {
		close(fds[i]);
	}
	wlr_log(WLR_ERROR, "Failed to defer a commit on its unsignaled implicit "
		"fences; dropping the buffer (surface %p)", (void *)surface);
	wlr_buffer_unlock(commit_deferral_take_discarded_buffer(surface, surface->pending.seq));
}

// Whether this system can observe implicit fences at all. Cached: it is a
// property of the running kernel, not of the buffer.
static bool implicit_fence_api_available(void) {
	static int available = -1;
	if (available == -1) {
		available = dmabuf_check_sync_file_import_export();
		if (!available) {
			wlr_log(WLR_INFO, "DMA_BUF_IOCTL_EXPORT_SYNC_FILE is unavailable; "
				"commits will not be deferred on implicit fences");
		}
	}
	return available;
}

enum commit_deferral_gate commit_deferral_gate_surface(
		struct wlr_surface *surface) {
	if (!commit_fence_deferral_enabled()) {
		return COMMIT_DEFERRAL_GATE_DISABLED;
	}

	if (!(surface->pending.committed & WLR_SURFACE_STATE_BUFFER) ||
			surface->pending.buffer == NULL) {
		return COMMIT_DEFERRAL_GATE_NO_BUFFER;
	}

	// Explicit-sync surfaces are synchronized exclusively via their acquire
	// point (the protocol disables implicit synchronization for them), and
	// linux-drm-syncobj-v1 defers their commits itself. Leftover implicit
	// fences on such a buffer can reflect unrelated or later GPU work, and in
	// the worst case a circular wait: client work queued against the same
	// buffer, gated on the release point, with implicit fences attached.
	if (linux_drm_syncobj_v1_has_surface_resource(surface)) {
		return COMMIT_DEFERRAL_GATE_EXPLICIT_SYNC;
	}

	// Other commit constraints can become ready before the buffer does.
	if (!implicit_fence_api_available()) {
		// Deliberately not fail-closed. This is a missing kernel capability,
		// not a failure to inspect a particular buffer: failing closed would
		// strip the buffer off every implicitly-synced commit on the system
		// and display nothing at all. Such a kernel gets upstream behaviour,
		// including upstream's exposure to the stall.
		return COMMIT_DEFERRAL_GATE_NO_FENCE_API;
	}

	return COMMIT_DEFERRAL_GATE_INSPECT;
}

enum implicit_fence_collect commit_deferral_collect_implicit_fences(
		struct wlr_buffer *buffer, struct wlr_renderer *renderer, int *fds, size_t *n) {
	*n = 0;

	struct wlr_dmabuf_attributes attribs;
	if (!wlr_buffer_get_dmabuf(buffer, &attribs)) {
		// Not a DMA-BUF: a wl_shm buffer, which the client wrote with the CPU
		// and which carries no GPU fences for the compositor to inherit.
		return IMPLICIT_FENCE_COLLECT_NONE;
	}
	int own_fd = renderer != NULL ? renderer_get_submit_sync_file(renderer) : -1;

	for (int i = 0; i < attribs.n_planes; i++) {
		bool duplicate = false;
		for (int j = 0; j < i; j++) {
			if (attribs.fd[j] == attribs.fd[i]) {
				duplicate = true;
				break;
			}
		}
		if (duplicate) {
			continue;
		}

		// The fences a reader would wait for.
		int fd = dmabuf_export_sync_file(attribs.fd[i], DMA_BUF_SYNC_READ);
		if (fd < 0) {
			// This plane's synchronization state is unknown, so the buffer's
			// is too. Fail closed rather than assume it is idle.
			goto fail;
		}

		bool error = false;
		if (sync_file_signalled(fd, &error)) {
			close(fd);
			continue;
		}
		if (error) {
			close(fd);
			goto fail;
		}

		// Some drivers attach every job's fence as a write fence to each
		// buffer in its submission, so a buffer the renderer has imported
		// carries the renderer's own job. Waiting for that job would delay a
		// buffer the client has finished.
		if (own_fd >= 0 && sync_file_pending_within(fd, own_fd)) {
			close(fd);
			continue;
		}

		fds[(*n)++] = fd;
	}

	return *n == 0 ?
		IMPLICIT_FENCE_COLLECT_NONE : IMPLICIT_FENCE_COLLECT_SOME;

fail:
	for (size_t i = 0; i < *n; i++) {
		close(fds[i]);
	}
	*n = 0;
	return IMPLICIT_FENCE_COLLECT_UNINSPECTABLE;
}

static void commit_deferral_defer_for_implicit_fences_inner(
		struct wlr_surface *surface, struct wl_client *client) {
	if (commit_deferral_gate_surface(surface) !=
			COMMIT_DEFERRAL_GATE_INSPECT) {
		return;
	}

	int fds[WLR_DMABUF_MAX_PLANES];
	size_t n = 0;
	switch (commit_deferral_collect_implicit_fences(surface->pending.buffer,
			surface->compositor->renderer, fds, &n)) {
	case IMPLICIT_FENCE_COLLECT_NONE:
		return;
	case IMPLICIT_FENCE_COLLECT_UNINSPECTABLE:
		wlr_log(WLR_ERROR, "Could not read the implicit fences of a committed "
			"buffer; dropping it (surface %p)", (void *)surface);
		wlr_buffer_unlock(commit_deferral_take_discarded_buffer(surface, surface->pending.seq));
		return;
	case IMPLICIT_FENCE_COLLECT_SOME:
		break;
	}

	wlr_log(WLR_DEBUG, "Deferring commit for %zu unsignaled implicit "
		"fence(s) on surface %p", n, (void *)surface);

	struct wl_event_loop *loop =
		wl_display_get_event_loop(wl_client_get_display(client));
	commit_deferral_defer_pending_on_fences(surface, loop, fds, n,
		commit_deferral_buffer_bytes(surface->pending.buffer));
}

bool commit_deferral_defer_for_implicit_fences(
		struct wlr_surface *surface, struct wl_client *client) {
	// Discarding an uninspectable buffer releases it and may run listeners.

	struct enforce_guard guard = {0};
	guard.surface_destroy.notify = handle_enforce_surface_destroy;
	wl_signal_add(&surface->events.destroy, &guard.surface_destroy);
	wl_list_init(&guard.client_destroy.link);

	commit_deferral_defer_for_implicit_fences_inner(surface, client);

	bool survived = !guard.gone;
	wl_list_remove(&guard.surface_destroy.link);
	return survived;
}

void commit_deferral_discard_pending(struct wlr_surface *surface) {
	assert(surface->handling_commit);
	surface->pending_rejected = true;
}

size_t commit_deferral_buffer_bytes(struct wlr_buffer *buffer) {
	if (buffer == NULL) {
		return 0;
	}

	struct wlr_dmabuf_attributes attribs;
	if (wlr_buffer_get_dmabuf(buffer, &attribs)) {
		size_t bytes = 0;
		for (int i = 0; i < attribs.n_planes; i++) {
			bytes += (size_t)attribs.stride[i] * (size_t)attribs.height;
		}
		return bytes;
	}

	// Not a DMA-BUF. The budgets exist to bound memory rather than to report
	// it, so guess high.
	if (buffer->width > 0 && buffer->height > 0) {
		return (size_t)buffer->width * (size_t)buffer->height * 4;
	}
	return 0;
}

struct wlr_buffer *commit_deferral_take_discarded_buffer(
		struct wlr_surface *surface, uint32_t seq) {
	struct wlr_surface_state *state = surface_find_state(surface, seq);
	if (state == NULL || !(state->committed & WLR_SURFACE_STATE_BUFFER) ||
			state->buffer == NULL) {
		return NULL;
	}

	// An unreadable fence makes a synchronized update impossible to apply.
	// Keep its claim blocked until client teardown even after the waiter
	// has closed its descriptors. Pending updates are checked at commit,
	// once their child dependencies have been captured.
	if (!surface->destroying && state != &surface->pending &&
			surface_cache_entry_is_atomic(surface_cache_entry(state))) {
		surface_cache_entry(state)->failed = true;
		commit_deferral_post_client_error(wl_resource_get_client(surface->resource),
			"Cannot acquire a buffer for a synchronized surface update");
	}

	return strip_state_buffer(surface, state);
}
