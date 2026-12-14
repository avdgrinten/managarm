src = [ 
	'src/main.cpp',
	'src/controller.cpp',
	'src/port.cpp',
	'src/command.cpp'
]

executable('block-ahci', src,
	dependencies : [ libarch, hw_proto_dep, mbus_proto_dep, libblockfs_dep, svrctl_proto_dep ],
	install : true
)

install_data('block-ahci.yml', install_dir : server)
