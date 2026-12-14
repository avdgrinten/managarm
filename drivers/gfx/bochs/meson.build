if host_machine.cpu_family() != 'x86_64'
	subdir_done()
endif

executable('gfx_bochs', 'src/main.cpp',
	dependencies : [drm_core_dep, svrctl_proto_dep],
	install : true
)

install_data('gfx-bochs.yml', install_dir : server)
