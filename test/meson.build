# Used to test internal symbols
lib_wlr_internal = static_library(
	versioned_name + '-internal',
	objects: lib_wlr.extract_all_objects(recursive: false),
	dependencies: wlr_deps,
	include_directories: [wlr_inc],
	install: false,
)

test(
	'global',
	executable(
		'test-global',
		'test_global.c',
		link_with: lib_wlr_internal,
		dependencies: wlr_deps + [dependency('wayland-client', kwargs: wayland_kwargs)],
		include_directories: wlr_inc,
		link_args: ['-Wl,--wrap=wl_global_destroy', '-Wl,--wrap=wl_event_source_timer_update'],
	),
)

test(
	'box',
	executable('test-box', 'test_box.c', dependencies: wlroots),
)

# The transaction test drives a real client connection over a socketpair in the
# test process, so it links libwayland-client next to libwayland-server. They
# ship together, so this is not a new build requirement in practice.
test_commit_deferral_exe = executable(
	'test-commit-deferral',
	'test_commit_deferral.c',
	protocols_client_header['presentation-time'],
	protocols_client_header['viewporter'],
	protocols_client_header['color-management-v1'],
	protocols_client_header['color-representation-v1'],
	protocols_client_header['xdg-shell'],
	protocols_client_header['ext-session-lock-v1'],
	protocols_client_header['wlr-layer-shell-unstable-v1'],
	link_with: lib_wlr_internal,
	dependencies: wlr_deps + [dependency('wayland-client', kwargs: wayland_kwargs)],
	include_directories: wlr_inc,
	link_args: ['-Wl,--wrap=calloc', '-Wl,--wrap=wl_array_add'],
)

test(
	'commit_deferral',
	test_commit_deferral_exe,
	env: {'WLR_COMMIT_FENCE_DEFERRAL': '1'},
)

test(
	'commit_deferral_disabled',
	test_commit_deferral_exe,
	env: {'WLR_COMMIT_FENCE_DEFERRAL': '0'},
)

if features.get('vulkan-renderer')
	test(
		'scene_gamma',
		executable('test-scene-gamma', 'test_scene_gamma.c', dependencies: wlroots),
		env: {'WLR_RENDERER': 'vulkan'},
	)
	test(
		'vulkan_stage_buffer',
		executable(
			'test-vulkan-stage-buffer',
			'test_vulkan_stage_buffer.c',
			link_with: lib_wlr_internal,
			dependencies: wlr_deps,
			include_directories: wlr_inc,
		),
	)
endif

test(
	'linux_drm_syncobj_v1',
	executable(
		'test-linux-drm-syncobj-v1',
		'test_linux_drm_syncobj_v1.c',
		protocols_client_header['linux-drm-syncobj-v1'],
		protocols_client_header['single-pixel-buffer-v1'],
		link_with: lib_wlr_internal,
		dependencies: wlr_deps + [dependency('wayland-client', kwargs: wayland_kwargs)],
		include_directories: wlr_inc,
	),
	env: {'WLR_COMMIT_FENCE_DEFERRAL': '1'},
)

test(
	'scene',
	executable(
		'test-scene',
		'test_scene.c',
		link_with: lib_wlr_internal,
		dependencies: wlr_deps,
		include_directories: wlr_inc,
	),
)

test(
	'xdg_foreign',
	executable(
		'test-xdg-foreign',
		'test_xdg_foreign.c',
		protocols_client_header['xdg-foreign-unstable-v1'],
		protocols_client_header['xdg-foreign-unstable-v2'],
		link_with: lib_wlr_internal,
		dependencies: wlr_deps + [dependency('wayland-client', kwargs: wayland_kwargs)],
		include_directories: wlr_inc,
	),
)

benchmark(
	'scene',
	executable('bench-scene', 'bench_scene.c', dependencies: wlroots),
	timeout: 30,
)

benchmark(
	'render-pass',
	executable('bench-render-pass', 'bench_render_pass.c', dependencies: wlroots),
	timeout: 30,
)

test(
	'cursor',
	executable(
		'test-cursor',
		'test_cursor.c',
		link_with: lib_wlr_internal,
		dependencies: wlr_deps,
		include_directories: wlr_inc,
	),
)
