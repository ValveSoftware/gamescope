catch2_dep = dependency('catch2-with-main', required: true)

srcdir = '../src'
unittest_src = []
foreach src : gamescope_core_src + ['Script/Script.cpp', 'convar_script.cpp']
	unittest_src += srcdir / src
endforeach

gamescope_tests = executable(
	'gamescope_tests',
	unittest_src + ['../src/color_helpers.cpp', '../src/edid.cpp', 'test_color_helpers.cpp', 'test_convar.cpp', 'test_edid.cpp', 'test_focus_placement.cpp', 'test_mangoapp_config.cpp', 'test_mangoapp_control.cpp', 'test_mode_list.cpp', 'test_present_timing_schedule.cpp', 'test_process.cpp', 'test_scanout_transform.cpp', 'test_swapchain_wire.cpp', 'test_upscale.cpp', 'test_utils_commit_queue.cpp', 'test_utils_parsers.cpp', 'test_utils_string.cpp', 'test_utils_vblank_schedule.cpp', 'test_vrclient_detect.cpp', 'test_lilypad_command_thread.cpp', 'test_lilypad_data_device.cpp', 'test_lilypad_delete_ptr.cpp', 'test_lilypad_display.cpp', 'test_lilypad_dmabuf.cpp', 'test_lilypad_fd.cpp', 'test_lilypad_layer_shell.cpp', 'test_lilypad_output.cpp', 'test_lilypad_pointer_constraints.cpp', 'test_lilypad_presentation.cpp', 'test_lilypad_rc.cpp', 'test_lilypad_region.cpp', 'test_lilypad_relative_pointer.cpp', 'test_lilypad_seat.cpp', 'test_lilypad_shm.cpp', 'test_lilypad_subsurface.cpp', 'test_lilypad_surface.cpp', 'test_lilypad_xdg_shell.cpp'] + swapchain_client_src + limiter_client_src + dmabuf_client_src + layer_shell_client_src + pointer_constraints_client_src + presentation_client_src + relative_pointer_client_src + xdg_shell_client_src + [swapchain_server_header],
	include_directories: [srcdir, sol2_include],
	dependencies: [catch2_dep, luajit_dep, cap_dep, displayinfo_dep, drm_dep, glm_dep, vulkan_dep, wlroots_dep, dep_wayland, wayland_server, pixman_dep, lilypad_dep, xkbcommon],
	cpp_args: gamescope_cpp_args,
	override_options: lilypad_cpp_std,
)

reaper_test_helper = executable('reaper_test_helper', 'reaper_test_helper.cpp')

test('convar', gamescope_tests, args: ['[convar]'])
test('lilypad/command_thread', gamescope_tests, args: ['[command_thread]'])
test('lilypad/data_device', gamescope_tests, args: ['[wayland_data_device]'])
test('lilypad/delete_ptr', gamescope_tests, args: ['[delete_ptr]'])
test('lilypad/display', gamescope_tests, args: ['[wayland_display]'])
test('lilypad/dmabuf', gamescope_tests, args: ['[wayland_dmabuf]'])
test('lilypad/fd', gamescope_tests, args: ['[fd]'])
test('lilypad/layer_shell', gamescope_tests, args: ['[wayland_layer_shell]'])
test('lilypad/output', gamescope_tests, args: ['[wayland_output]'])
test('lilypad/pointer_constraints', gamescope_tests, args: ['[wayland_pointer_constraints]'])
test('lilypad/presentation', gamescope_tests, args: ['[wayland_presentation]'])
test('lilypad/rc', gamescope_tests, args: ['[rc]'])
test('lilypad/region', gamescope_tests, args: ['[region]'])
test('lilypad/relative_pointer', gamescope_tests, args: ['[wayland_relative_pointer]'])
test('lilypad/seat', gamescope_tests, args: ['[wayland_seat]'])
test('lilypad/shm', gamescope_tests, args: ['[wayland_shm]'])
test('lilypad/subsurface', gamescope_tests, args: ['[wayland_subsurface]'])
test('lilypad/surface', gamescope_tests, args: ['[wayland_surface]'])
test('lilypad/xdg_shell', gamescope_tests, args: ['[wayland_xdg_shell]'])
test('color_helpers', gamescope_tests, args: ['[color_helpers]'])
test('edid', gamescope_tests, args: ['[edid]'])
test('focus_placement', gamescope_tests, args: ['[focus_placement]'])
test('mangoapp_config', gamescope_tests, args: ['[mangoapp_config]'])
test('mangoapp_control', gamescope_tests, args: ['[mangoapp_control]'])
test('mode_list', gamescope_tests, args: ['[mode_list]'])
test('present_timing_schedule', gamescope_tests, args: ['[present_timing_schedule]'])
test('scanout_transform', gamescope_tests, args: ['[scanout_transform]'])
test('swapchain_wire', gamescope_tests, args: ['[swapchain_wire]'])
test('upscale', gamescope_tests, args: ['[upscale]'])
test('utils/commit_queue', gamescope_tests, args: ['[commit_queue]'])
test('utils/parsers', gamescope_tests, args: ['[parsers]'])
test('utils/process', gamescope_tests, args: ['[process]'], depends: [reaper_test_helper])
test('utils/string', gamescope_tests, args: ['[string]'])
test('utils/vblank_schedule', gamescope_tests, args: ['[vblank_schedule]'])
test('vrclient_detect', gamescope_tests, args: ['[vrclient_detect]'])

if get_option('enable_gamescope_wsi_layer')
	present_timing_layer_tests = executable(
		'present_timing_layer_tests',
		['test_present_timing.cpp', 'test_present_timing_layer.cpp', protocols_client_src, swapchain_server_header],
		dependencies: [catch2_dep, vkroots_dep, vulkan_dep, dep_xcb, dep_x11, dep_x11_xcb, glm_dep, wayland_client, wayland_server],
	)
	test('present_timing', present_timing_layer_tests, args: ['[present_timing]'])
	test('present_timing_layer', present_timing_layer_tests, args: ['[present_timing_layer]'])
endif
