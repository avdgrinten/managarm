if host_machine.cpu_family() != 'x86_64'
	subdir_done()
endif

kbd_sources = files(
	'src/main.cpp',
	'src/mouse/alps.cpp',
	'src/mouse/elantech.cpp',
)

executable('ps2-hid', kbd_sources,
	dependencies : [ evbackend_dep, hw_proto_dep ],
	install : true
)

install_data('input-atkbd.yml', install_dir : server)
