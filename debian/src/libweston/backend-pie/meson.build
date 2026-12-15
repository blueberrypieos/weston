# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The Blueberry Pie OS Authors

if not get_option('backend-pie')
	subdir_done()
endif
if host_machine.system() != 'darwin'
	error('The pie backend requires Darwin')
endif

config_h.set('BUILD_PIE_COMPOSITOR', '1')

plugin_pie = shared_library(
	'pie-backend',
	[ 'pie.c', presentation_time_server_protocol_h ],
	include_directories: common_inc,
	dependencies: [
		dep_libweston_private,
		dep_libdrm_headers,
		dep_libinput_backend,
		dep_session_helper,
		dependency('libudev'),
		dependency('IOSurface'),
		declare_dependency(link_args: [ '-framework', 'CoreFoundation' ]),
	],
	name_prefix: '',
	name_suffix: plugin_suffix,
	install_rpath: plugin_rpath,
	install: true,
	install_dir: dir_module_libweston,
)
env_modmap += 'pie-backend.so=@0@;'.format(plugin_pie.full_path())
install_headers('../../include/libweston/backend-pie.h', subdir: dir_include_libweston_install)
