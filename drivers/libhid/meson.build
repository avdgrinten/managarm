inc = [ 'include' ]
deps = [ evbackend_dep, core_dep ]
src = files(
	'src/hid.cpp',
	'src/quirks.cpp',
	'src/handler/multitouch.cpp',
	'src/handler/touchpad.cpp',
	'src/quirks/wacom.cpp',
)

libhid = shared_library('hid', src,
	dependencies : deps,
	include_directories : inc,
	install : true
)

hid_dep = declare_dependency(
	link_with : libhid,
	dependencies : deps,
	include_directories : inc
)
