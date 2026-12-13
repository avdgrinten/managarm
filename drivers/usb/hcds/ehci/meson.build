executable('ehci', 'src/main.cpp',
	dependencies : [ libarch, hw_proto_dep, mbus_proto_dep, usb_proto_dep, kernlet_proto_dep, svrctl_proto_dep ],
	install : true
)

install_data('ehci.yml', install_dir : server)
