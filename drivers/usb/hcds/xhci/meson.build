executable('xhci', 'src/main.cpp', 'src/ring.cpp',
	dependencies : [ libarch, core_dep, hw_proto_dep, mbus_proto_dep, usb_proto_dep, kernlet_proto_dep, svrctl_proto_dep ],
	install : true
)

install_data('xhci.yml', install_dir : server)
