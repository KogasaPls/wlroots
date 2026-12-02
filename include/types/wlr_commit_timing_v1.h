#ifndef TYPES_WLR_COMMIT_TIMING_V1_H
#define TYPES_WLR_COMMIT_TIMING_V1_H

#include <stdbool.h>
#include <stdint.h>

struct wlr_output;
struct wlr_surface;

/** All times are CLOCK_MONOTONIC nanoseconds. */
static inline bool commit_timing_should_hold(int64_t release, int64_t now,
		bool has_held) {
	return has_held || release > now;
}

/**
 * Test-only accessors for the protocol state of a surface. The release time
 * of the first or last held commit, or -1 when the surface holds none or has
 * no commit timing state.
 */
int64_t commit_timing_surface_head_release(struct wlr_surface *surface);
int64_t commit_timing_surface_tail_release(struct wlr_surface *surface);

/**
 * Test-only: the output assigned to the surface, or NULL.
 */
struct wlr_output *commit_timing_surface_output(struct wlr_surface *surface);

#endif
