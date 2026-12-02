/*
 * This an unstable interface of wlroots. No guarantees are made regarding the
 * future consistency of this API.
 */
#ifndef WLR_USE_UNSTABLE
#error "Add -DWLR_USE_UNSTABLE to enable unstable wlroots features"
#endif

#ifndef WLR_TYPES_WLR_COMMIT_TIMING_V1_H
#define WLR_TYPES_WLR_COMMIT_TIMING_V1_H

#include <stdint.h>
#include <wayland-server-core.h>

struct wlr_output;
struct wlr_surface;
struct commit_timing_surface;

/**
 * A wp_commit_timing_manager_v1 global. Commits with a timestamp are held
 * until their release time. Held commits belong to the surface, not to the
 * timer: destroying a timer leaves them held, destroying the surface discards
 * them.
 */
struct wlr_commit_timing_manager_v1 {
	struct wl_global *global;

	struct {
		struct wl_signal new_timer; // struct wlr_commit_timing_manager_v1_new_timer_event
		struct wl_signal destroy;
	} events;

	struct {
		struct wl_listener display_destroy;
	} WLR_PRIVATE;
};

/**
 * A wp_commit_timer_v1 object.
 */
struct wlr_commit_timer_v1 {
	struct wl_resource *resource;
	// NULL once the surface is destroyed
	struct wlr_surface *surface;

	struct {
		struct wl_signal destroy;
	} events;

	struct {
		// NULL once the surface is destroyed
		struct commit_timing_surface *state;
	} WLR_PRIVATE;
};

struct wlr_commit_timing_manager_v1_new_timer_event {
	struct wlr_commit_timer_v1 *timer;
};

/**
 * Create the wp_commit_timing_manager_v1 global.
 */
struct wlr_commit_timing_manager_v1 *wlr_commit_timing_manager_v1_create(
	struct wl_display *display, uint32_t version);

/**
 * Identify the output the timer's surface is presented on. NULL clears it.
 * Setting or changing the output preserves existing timing constraints.
 * Does nothing once the surface is destroyed.
 */
void wlr_commit_timer_v1_set_output(struct wlr_commit_timer_v1 *timer,
	struct wlr_output *output);

#endif
