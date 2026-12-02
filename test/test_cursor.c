#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <wlr/types/wlr_compositor.h>
#include "types/wlr_cursor.h"

static void check_cursor_size(struct wlr_surface *surface, float scale,
		int expected_width, int expected_height) {
	struct wlr_fbox src;
	wlr_surface_get_buffer_source_box(surface, &src);
	double width, height;
	surface_cursor_get_dst_size(surface, &src, scale, &width, &height);
	assert(round(width * scale) == expected_width);
	assert(round(height * scale) == expected_height);
}

int main(void) {
#ifdef NDEBUG
	fputs("NDEBUG must be disabled for tests\n", stderr);
	return 1;
#endif
	struct wlr_surface surface = {0};
	struct wlr_surface_state *state = &surface.current;
	state->scale = 1;
	state->viewport.has_dst = true;
	state->width = state->viewport.dst_width = 43;
	state->height = state->viewport.dst_height = 43;
	state->buffer_width = state->buffer_height = 64;
	check_cursor_size(&surface, 1.5f, 64, 64);

	// A different viewport size still requests resampling.
	state->width = state->viewport.dst_width = 42;
	check_cursor_size(&surface, 1.5f, 63, 65);
	state->width = state->viewport.dst_width = 43;

	// Keep a transformed non-square buffer at its native size too.
	state->buffer_width = 48;
	state->transform = WL_OUTPUT_TRANSFORM_90;
	state->height = state->viewport.dst_height = 32;
	check_cursor_size(&surface, 1.5f, 64, 48);

	// Scaling just one axis is still an explicit resize of the image.
	state->height = state->viewport.dst_height = 20;
	check_cursor_size(&surface, 1.5f, 65, 30);

	// A crop is never the whole pre-scaled cursor.
	state->transform = WL_OUTPUT_TRANSFORM_NORMAL;
	state->buffer_width = 64;
	state->height = state->viewport.dst_height = 43;
	state->viewport.has_src = true;
	state->viewport.src = (struct wlr_fbox){ .x = 1, .width = 63, .height = 64 };
	check_cursor_size(&surface, 1.5f, 65, 65);

	// At integer output scales the viewport destination is exact.
	state->viewport.has_src = false;
	state->width = state->viewport.dst_width = 32;
	state->height = state->viewport.dst_height = 32;
	check_cursor_size(&surface, 2.f, 64, 64);
	state->buffer_width = state->buffer_height = 65;
	check_cursor_size(&surface, 2.f, 64, 64);
	return 0;
}
