#ifndef RENDER_WLR_RENDERER_H
#define RENDER_WLR_RENDERER_H

#include <wlr/render/wlr_renderer.h>

/**
 * Automatically select and create a renderer suitable for the DRM FD.
 */
struct wlr_renderer *renderer_autocreate_with_drm_fd(int drm_fd);
/**
 * Get a sync_file for the work the renderer submitted most recently, or -1 if
 * the renderer cannot provide one. The renderer keeps ownership of the FD.
 */
int renderer_get_submit_sync_file(struct wlr_renderer *renderer);

#endif
