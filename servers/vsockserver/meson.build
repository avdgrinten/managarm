executable('vsockserver', [ 'src/main.cpp', 'src/device.cpp', 'src/socket.cpp', 'src/stack.cpp' ],
	dependencies : [ fs_proto_dep, mbus_proto_dep, svrctl_proto_dep, virtio_core_dep, core_dep ],
	install : true
)

install_data('vsockserver.yml', install_dir : server)
