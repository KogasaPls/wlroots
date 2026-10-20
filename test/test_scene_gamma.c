#include <assert.h>
#include <drm_fourcc.h>
#include <stdio.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/render/allocator.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_gamma_control_v1.h>
#include <wlr/types/wlr_scene.h>

static uint32_t read_pixel(struct wlr_renderer *renderer, const struct wlr_output_state *state) {
	struct wlr_texture *texture = wlr_texture_from_buffer(renderer, state->buffer);
	assert(texture);
	uint32_t pixel = 0;
	assert(wlr_texture_read_pixels(texture, &(struct wlr_texture_read_pixels_options){
		.data = &pixel, .format = DRM_FORMAT_XRGB8888, .stride = 4,
		.src_box = { .width = 1, .height = 1 },
		.wait_timeline = state->wait_timeline, .wait_point = state->wait_point,
	}));
	wlr_texture_destroy(texture);
	return pixel & 0xFFFFFF;
}

static size_t gamma_size(struct wlr_output *output) {
	return 2;
}

static bool accept_state(struct wlr_output *output, const struct wlr_output_state *state) {
	return true;
}

static void test_hardware_gamma(struct wlr_scene_output *scene_output,
		struct wlr_gamma_control_v1 *control) {
	struct wlr_output *output = scene_output->output;
	const struct wlr_output_impl *saved = output->impl;
	struct wlr_output_impl mock = *saved;
	mock.test = mock.commit = accept_state;
	mock.get_gamma_size = gamma_size;
	output->impl = &mock;

	// Keep a copy of the first state and submit it after the newer LUT.
	struct wlr_gamma_control_manager_v1_set_gamma_event gamma = {
		.output = output, .control = control,
	};
	struct wl_signal *set_gamma = &control->manager->events.set_gamma;
	struct wlr_output_state first, late, current, next;
	wlr_output_state_init(&first);
	wlr_output_state_init(&late);
	wlr_output_state_init(&current);
	wlr_output_state_init(&next);
	wl_signal_emit_mutable(set_gamma, &gamma);
	assert(wlr_scene_output_build_state(scene_output, &first, NULL));
	assert(first.color_transform && wlr_output_state_copy(&late, &first));
	wlr_output_state_finish(&first);
	control->table[3] = UINT16_MAX / 3;
	wl_signal_emit_mutable(set_gamma, &gamma);
	assert(wlr_scene_output_build_state(scene_output, &current, NULL));
	assert(current.color_transform && current.color_transform != late.color_transform);
	assert(wlr_output_commit_state(output, &current));
	assert(!wlr_scene_output_content_changed(scene_output));
	assert(wlr_output_commit_state(output, &late));
	assert(output->color_transform == late.color_transform);
	assert(wlr_scene_output_content_changed(scene_output) && output->needs_frame);
	assert(wlr_scene_output_build_state(scene_output, &next, NULL));
	assert(next.color_transform == current.color_transform);
	assert(wlr_output_commit_state(output, &next));
	assert(!wlr_scene_output_content_changed(scene_output));
	wlr_output_state_finish(&next);

	// An explicit transform supplied by the compositor is independent.
	wlr_output_state_set_color_transform(&late, NULL);
	assert(wlr_output_commit_state(output, &late));
	assert(!output->color_transform && !wlr_scene_output_content_changed(scene_output));
	wlr_output_state_finish(&late);
	wlr_output_state_finish(&current);

	// A scene-requested reset can also arrive late.
	gamma.control = NULL;
	wl_signal_emit_mutable(set_gamma, &gamma);
	wlr_output_state_init(&late);
	assert(wlr_scene_output_build_state(scene_output, &late, NULL));
	assert((late.committed & WLR_OUTPUT_STATE_COLOR_TRANSFORM) && !late.color_transform);
	gamma.control = control;
	wl_signal_emit_mutable(set_gamma, &gamma);
	assert(wlr_scene_output_commit(scene_output, NULL));
	assert(output->color_transform && !wlr_scene_output_content_changed(scene_output));
	assert(wlr_output_commit_state(output, &late));
	assert(!output->color_transform && wlr_scene_output_content_changed(scene_output));
	assert(wlr_scene_output_commit(scene_output, NULL));
	assert(output->color_transform && !wlr_scene_output_content_changed(scene_output));
	wlr_output_state_finish(&late);
	output->impl = saved;
}

int main(void) {
#ifdef NDEBUG
	fputs("NDEBUG must be disabled for tests\n", stderr);
	return 1;
#endif
	struct wl_display *display = wl_display_create();
	assert(display);
	struct wlr_backend *backend = wlr_headless_backend_create(wl_display_get_event_loop(display));
	assert(backend && wlr_backend_start(backend));
	struct wlr_renderer *renderer = wlr_renderer_autocreate(backend);
	if (renderer == NULL || !renderer->features.output_color_transform) {
		wlr_renderer_destroy(renderer);
		wlr_backend_destroy(backend);
		wl_display_destroy(display);
		return 77;
	}
	struct wlr_allocator *allocator = wlr_allocator_autocreate(backend, renderer);
	assert(allocator);
	struct wlr_output *output = wlr_headless_add_output(backend, 32, 32);
	assert(output && wlr_output_init_render(output, allocator, renderer));
	assert(wlr_output_get_gamma_size(output) == 0 && renderer->features.output_color_transform);
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);
	assert(wlr_output_commit_state(output, &state));
	wlr_output_state_finish(&state);

	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);
	assert(wlr_scene_rect_create(&scene->tree, 32, 32, (float[]){1, 1, 1, 1}));
	struct wlr_gamma_control_manager_v1 *manager = wlr_gamma_control_manager_v1_create(display);
	assert(manager);
	wlr_scene_set_gamma_control_manager_v1(scene, manager);
	struct wlr_scene_output *scene_output = wlr_scene_output_create(scene, output);
	wlr_output_state_init(&state);
	assert(scene_output && wlr_scene_output_build_state(scene_output, &state, NULL));
	uint32_t original = read_pixel(renderer, &state);
	assert(wlr_output_commit_state(output, &state));
	wlr_output_state_finish(&state);
	assert(!wlr_scene_output_content_changed(scene_output));

	uint16_t table[] = { 0, UINT16_MAX, 0, UINT16_MAX / 2, 0, UINT16_MAX / 4 };
	struct wlr_gamma_control_v1 control = {
		.output = output, .manager = manager, .table = table, .ramp_size = 2,
	};
	struct wlr_gamma_control_manager_v1_set_gamma_event gamma = {
		.output = output, .control = &control,
	};
	wl_signal_emit_mutable(&manager->events.set_gamma, &gamma);
	assert(wlr_scene_output_content_changed(scene_output));

	// Exhaust the swapchain to fail the first build, then abandon a successful build.
	struct wlr_buffer *held[WLR_SWAPCHAIN_CAP];
	size_t n = 0;
	while (n < WLR_SWAPCHAIN_CAP && (held[n] = wlr_swapchain_acquire(output->swapchain)) != NULL) {
		n++;
	}
	wlr_output_state_init(&state);
	assert(!wlr_scene_output_build_state(scene_output, &state, NULL));
	for (size_t i = 0; i < n; i++) {
		wlr_buffer_unlock(held[i]);
	}
	assert(wlr_scene_output_content_changed(scene_output));
	assert(wlr_scene_output_build_state(scene_output, &state, NULL));
	wlr_output_state_finish(&state);
	assert(wlr_scene_output_content_changed(scene_output));

	wlr_output_state_init(&state);
	assert(wlr_scene_output_build_state(scene_output, &state, NULL));
	uint32_t tinted = read_pixel(renderer, &state);
	assert(tinted != original);
	state.buffer_src_box = (struct wlr_fbox){ .width = 64, .height = 64 };
	assert(!wlr_output_commit_state(output, &state));
	assert(wlr_scene_output_content_changed(scene_output));
	state.buffer_src_box = (struct wlr_fbox){0};
	assert(wlr_output_commit_state(output, &state));
	assert(!wlr_scene_output_content_changed(scene_output));

	// An older state can still be submitted after the client resets its LUT.
	gamma.control = NULL;
	wl_signal_emit_mutable(&manager->events.set_gamma, &gamma);
	assert(wlr_output_commit_state(output, &state));
	assert(wlr_scene_output_content_changed(scene_output));
	wlr_output_state_finish(&state);
	wlr_output_state_init(&state);
	assert(wlr_scene_output_build_state(scene_output, &state, NULL));
	assert(read_pixel(renderer, &state) == original);
	assert(wlr_output_commit_state(output, &state));
	assert(!wlr_scene_output_content_changed(scene_output));
	wlr_output_state_finish(&state);

	test_hardware_gamma(scene_output, &control);
	wlr_scene_node_destroy(&scene->tree.node);
	wlr_output_destroy(output);
	wlr_allocator_destroy(allocator);
	wlr_renderer_destroy(renderer);
	wlr_backend_destroy(backend);
	wl_display_destroy(display);
	return 0;
}
