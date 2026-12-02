#ifndef TYPES_WLR_CURSOR_H
#define TYPES_WLR_CURSOR_H

#include <wlr/types/wlr_cursor.h>

void surface_cursor_get_dst_size(const struct wlr_surface *surface,
	const struct wlr_fbox *src_box, float scale,
	double *dst_width, double *dst_height);

#endif
