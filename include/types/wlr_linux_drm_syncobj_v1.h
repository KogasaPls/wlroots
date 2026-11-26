#ifndef TYPES_WLR_LINUX_DRM_SYNCOBJ_V1_H
#define TYPES_WLR_LINUX_DRM_SYNCOBJ_V1_H

#include <stdbool.h>

struct wlr_surface;
struct wlr_surface_state;

bool linux_drm_syncobj_v1_has_surface_resource(struct wlr_surface *surface);
void linux_drm_syncobj_v1_discard_buffer(struct wlr_surface *surface,
	struct wlr_surface_state *state);

#endif
