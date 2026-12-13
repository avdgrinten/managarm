executable('storage', 'src/main.cpp',
	dependencies : [ core_dep, mbus_proto_dep, usb_proto_dep, libblockfs_dep, svrctl_proto_dep ],
	install : true
)

install_data('usb-storage.yml', install_dir : server)
