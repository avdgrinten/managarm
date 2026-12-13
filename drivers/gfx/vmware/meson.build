if host_machine.cpu_family() != 'x86_64'
	subdir_done()
endif

executable('gfx_vmware', 'src/main.cpp',
	dependencies : [ drm_core_dep, svrctl_proto_dep ],
	install : true
)

install_data('gfx-vmware.yml', install_dir : server)
