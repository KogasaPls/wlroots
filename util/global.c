#include "util/global.h"

static void handle_withdrawn(struct wl_global *global) {
	wl_global_destroy(global);
}

void wlr_global_destroy_safe(struct wl_global *global) {
	// Clients may still bind the global until they have processed its removal.
	// Keep it alive, inert, until every registry which has seen it has either
	// acknowledged the removal or been destroyed.
	wl_global_set_user_data(global, NULL);
	wl_global_set_withdrawn_listener(global, handle_withdrawn);
	wl_global_remove(global);
}
