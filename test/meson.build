# Used to test internal symbols
lib_wlr_internal = static_library(
	versioned_name + '-internal',
	objects: lib_wlr.extract_all_objects(recursive: false),
	dependencies: wlr_deps,
	include_directories: [wlr_inc],
	install: false,
)

test(
	'box',
	executable('test-box', 'test_box.c', dependencies: wlroots),
)

if features.get('vulkan-renderer')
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
