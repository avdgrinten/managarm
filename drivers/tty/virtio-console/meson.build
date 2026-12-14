executable('virtio-console', [ 'src/main.cpp', 'src/console.cpp' ],
	dependencies : [ mbus_proto_dep, virtio_core_dep, kerncfg_proto_dep ],
	install : true
)

install_data('tty-virtio-console.yml', install_dir : server)
