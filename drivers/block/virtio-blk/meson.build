executable('virtio-block', [ 'src/main.cpp', 'src/block.cpp' ],
	dependencies : [ libblockfs_dep, virtio_core_dep, svrctl_proto_dep ],
	install : true
)

install_data('virtio-block.yml', install_dir : server)
