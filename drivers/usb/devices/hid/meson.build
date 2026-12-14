src = files(
	'src/main.cpp',
	'src/quirks.cpp',
	'src/handler/multitouch.cpp',
	'src/quirks/wacom.cpp',
)

executable('hid', src,
	dependencies : [evbackend_dep, core_dep],
	install : true
)

install_data('input-usbhid.yml', install_dir : server)
