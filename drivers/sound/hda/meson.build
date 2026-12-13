src = [
	'src/main.cpp',
	'src/controller.cpp',
	'src/kernel_api.cpp',
]

executable('snd-hda', src,
	dependencies : [ libarch, hw_proto_dep, libsound_dep, uhda_dep, svrctl_proto_dep ],
	install : true
)

install_data('snd-hda.yml', install_dir : server)
