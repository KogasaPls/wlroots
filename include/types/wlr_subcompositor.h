#ifndef TYPES_WLR_SUBCOMPOSITOR_H
#define TYPES_WLR_SUBCOMPOSITOR_H

#include <wlr/types/wlr_subcompositor.h>

// Keep the submitted position for window geometry even when a discarded
// transaction leaves the previous position and stacking order on display.
struct subsurface {
	struct wlr_subsurface base;
	int32_t submitted_x, submitted_y;
};

static inline struct subsurface *subsurface_from_wlr(struct wlr_subsurface *base) {
	struct subsurface *sub;
	return wl_container_of(base, sub, base);
}

void subsurface_consider_map(struct wlr_subsurface *subsurface);
void subsurface_handle_parent_commit(struct wlr_subsurface *subsurface, struct wl_list *ready);

bool subsurface_is_synchronized(struct wlr_subsurface *subsurface);
// Only heap-allocated cached updates carry transaction bookkeeping.
struct surface_cache_entry {
	struct wlr_surface_state state;
	struct wlr_surface *surface;
	struct wl_list ready_link;
	// Edges between cached updates. A parent applying immediately has no entry.
	struct surface_cache_entry *parent;
	struct wl_list children; // surface_cache_entry.parent_link
	struct wl_list parent_link;
	struct wl_list blocker_link; // commit_deferral.charged_states
	struct wl_list charge_link; // commit_deferral_surface_count.states
	size_t blocked_children;
	uint32_t parent_seq;
	bool synchronized, claimed, failed;
	bool keep_subsurface_layout;
	bool unmaps_discarded; // a null attachment after frames that were dropped
};

static inline struct surface_cache_entry *surface_cache_entry(struct wlr_surface_state *state) {
	struct surface_cache_entry *entry;
	return wl_container_of(state, entry, state);
}

struct wlr_surface_state *surface_find_state(struct wlr_surface *surface, uint32_t seq);
static inline bool surface_cache_entry_is_atomic(struct surface_cache_entry *entry) {
	return entry->synchronized || entry->claimed || !wl_list_empty(&entry->children);
}

struct wlr_surface *surface_claimed_parent(struct wlr_surface *surface, uint32_t *seq);
void surface_apply_claimed(struct wlr_subsurface *subsurface, struct wl_list *ready);
void surface_dispatch_ready(struct wl_list *ready);
void surface_detach_subsurface_updates(struct wlr_subsurface *subsurface,
	struct wl_list *ready);
void surface_desynchronize_subtree(struct wlr_surface *surface,
	struct wl_list *ready);
void surface_get_extents(struct wlr_surface *surface, struct wlr_box *box,
	bool use_submitted_size);

#endif
