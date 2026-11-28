#ifndef TYPES_WLR_COMMIT_DEFERRAL_H
#define TYPES_WLR_COMMIT_DEFERRAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

struct wlr_buffer;
struct wlr_renderer;
struct wlr_surface;
struct wlr_surface_state;
struct commit_deferral_context;

// Read once at startup. WLR_COMMIT_FENCE_DEFERRAL=0 selects upstream fence
// scheduling.
bool commit_fence_deferral_enabled(void);

// Limits on simultaneously deferred attachments, per surface, client and
// display.
#define COMMIT_DEFERRAL_MAX_OUTSTANDING 8
#define COMMIT_DEFERRAL_MAX_CLIENT_BYTES (256 * 1024 * 1024)
#define COMMIT_DEFERRAL_MAX_TOTAL_BYTES (512 * 1024 * 1024)
#define COMMIT_DEFERRAL_MAX_CLIENT_FDS 64
#define COMMIT_DEFERRAL_MAX_TOTAL_FDS 512
// wl_event_loop_add_fd() duplicates the descriptor kept by the fence waiter.
#define COMMIT_DEFERRAL_FDS_PER_WATCH 2

// Count cached updates separately. One stalled attachment can hold many
// subsequent bufferless commits.
#define COMMIT_DEFERRAL_MAX_CACHED_PER_SURFACE 32
#define COMMIT_DEFERRAL_MAX_CACHED_PER_CLIENT 512
#define COMMIT_DEFERRAL_MAX_CACHED_TOTAL 4096

// Estimated retained storage and owned fence descriptors for one attachment.
struct commit_deferral_cost {
	size_t bytes;
	size_t fds;
};

// Embed in the owner of a fence wait. The owner holds a pending-state lock
// until readiness or discard.
struct commit_deferral {
	// Recheck on an output frame. May finish and free the owner if the fence
	// has signaled.
	void (*apply_if_ready)(struct commit_deferral *deferral);

	// Discard the attachment, release its fence state, and finish the wait. May
	// free the owner.
	void (*coalesce)(struct commit_deferral *deferral);

	struct wlr_surface *surface;
	// The surface's client, or NULL if it has no resource. Cached because it
	// is needed after the surface may already be gone.
	struct wl_client *client;
	struct commit_deferral_cost cost;
	struct wl_list charged_states; // surface_cache_entry.blocker_link
	struct wl_list uncounted_link; // commit_deferral_context.uncounted_waits
	// Sequence number returned by wlr_surface_lock_pending().
	uint32_t cached_seq;

	// Cleared at display teardown so a surviving owner can still finish.
	struct commit_deferral_context *ctx;
	struct wl_list link; // commit_deferral_context.deferrals, oldest first
	struct wl_list outputs; // commit_deferral_output.link
};

// Initialize before taking the owner lock. An initialized wait can be finished
// without registering it.
void commit_deferral_init(struct commit_deferral *deferral);

// Inspect a finalized attachment before caching or applying it. Returns false
// if a release listener destroyed the surface.
bool commit_deferral_defer_for_implicit_fences(struct wlr_surface *surface,
	struct wl_client *client);

// Charge a newly cached state when a live deferral can hold up its transaction.
void commit_deferral_count_cached(struct wlr_surface *surface,
	struct wlr_surface_state *state);

// Remove a charge before applying or destroying the state. Safe for uncharged
// states.
void commit_deferral_uncount_cached(struct wlr_surface *surface,
	struct wlr_surface_state *state);

// Recheck the charges of waits that could use a retiring subsurface edge.
// No listeners may run between collecting the charges and reassigning them.
struct commit_deferral_context *commit_deferral_collect_detaching_charges(
	struct wlr_surface *surface, struct wl_list *charges);
void commit_deferral_reassign_charges(struct commit_deferral_context *ctx,
	struct wl_list *charges);

// Number of charged cached states for this surface.
size_t commit_deferral_cached_count(struct wlr_surface *surface);

// Read the display ledger. A display with no deferrals has an empty ledger.
size_t commit_deferral_total_cached(struct wl_display *display);
bool commit_deferral_client_counts_empty(struct wl_display *display);

// If the newest cached update hides the surface, drop the frames it waits
// behind and apply the queue. Returns false if the queue has to wait.
// Otherwise the surface may have been destroyed.
bool commit_deferral_apply_unmap(struct wlr_surface *surface);

// Enforce attachment and cached-update budgets after caching, when dispatching
// listeners is safe. Discarding a fence retains subsurface dependencies.
void commit_deferral_enforce_cached_counts(struct wlr_surface *surface,
	struct wl_client *client);

// Register the pending lock and install best-effort frame callbacks. If
// registration fails the discard callback runs immediately and may free the
// owner.
void commit_deferral_start(struct commit_deferral *deferral,
	struct wlr_surface *surface, uint32_t cached_seq,
	struct commit_deferral_cost cost,
	void (*apply_if_ready)(struct commit_deferral *deferral),
	void (*coalesce)(struct commit_deferral *deferral));

// Remove frame callbacks and accounting before releasing the owner lock.
// Unlocking a cached update can dispatch compositor code.
void commit_deferral_finish(struct commit_deferral *deferral,
	struct wlr_surface *surface, uint32_t cached_seq);

// Detach the buffer and discard its sync points. The caller owns the buffer
// lock and releases it after retiring the waiter. Buffer release runs listeners.
struct wlr_buffer *commit_deferral_take_discarded_buffer(
	struct wlr_surface *surface, uint32_t seq);

// Reject the pending update during client_commit after reporting a fatal client
// error.
void commit_deferral_discard_pending(struct wlr_surface *surface);

// Report a fatal error to the client and to the log. Nothing is sent once
// wl_client_destroy() has begun: it destroys the display resource before any
// other resource, and wl_client_post_*() dereference it unconditionally.
void commit_deferral_post_client_error(struct wl_client *client,
	const char *format, ...) _WLR_ATTRIB_PRINTF(2, 3);

// Estimate storage retained by the buffer for budget accounting.
size_t commit_deferral_buffer_bytes(struct wlr_buffer *buffer);

// Whether a pending attachment needs implicit fence inspection.
enum commit_deferral_gate {
	// Deferral is switched off (WLR_COMMIT_FENCE_DEFERRAL=0).
	COMMIT_DEFERRAL_GATE_DISABLED,
	// No new buffer in this commit, so no fences to wait for.
	COMMIT_DEFERRAL_GATE_NO_BUFFER,
	// linux-drm-syncobj-v1 owns this surface's synchronization.
	COMMIT_DEFERRAL_GATE_EXPLICIT_SYNC,
	// The kernel has no DMA_BUF_IOCTL_EXPORT_SYNC_FILE, so implicit fences
	// cannot be observed at all on this system.
	COMMIT_DEFERRAL_GATE_NO_FENCE_API,
	// Inspect the buffer's implicit fences and defer if any is unsignaled.
	COMMIT_DEFERRAL_GATE_INSPECT,
};

// Inspect the protocol and buffer state before exporting any DMA-BUF fences.
enum commit_deferral_gate commit_deferral_gate_surface(
	struct wlr_surface *surface);

enum implicit_fence_collect {
	// The buffer has no such fences: either it is not a DMA-BUF at all (a
	// wl_shm buffer the client filled with the CPU), or every fence it has is
	// already signalled.
	IMPLICIT_FENCE_COLLECT_NONE,
	// At least one fence is unsignaled, and the sync files naming them have
	// been handed to the caller.
	IMPLICIT_FENCE_COLLECT_SOME,
	// A plane's fences could not be read, so nothing can be concluded about
	// the buffer. Distinct from NONE on purpose: "I could not look" must never
	// be recorded as "there was nothing there".
	IMPLICIT_FENCE_COLLECT_UNINSPECTABLE,
};

// Export read fences into fds (capacity WLR_DMABUF_MAX_PLANES). The caller owns
// the n returned descriptors. Fences of the renderer's own work are left out;
// the renderer may be NULL.
enum implicit_fence_collect commit_deferral_collect_implicit_fences(
	struct wlr_buffer *buffer, struct wlr_renderer *renderer, int *fds, size_t *n);

// Takes ownership of all n outstanding descriptors, including on failure. The
// caller has finalized the pending buffer.
void commit_deferral_defer_pending_on_fences(struct wlr_surface *surface,
	struct wl_event_loop *loop, int *fds, size_t n, size_t bytes);

#endif
