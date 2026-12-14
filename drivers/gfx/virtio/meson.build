src = [
	'src/main.cpp',
	'src/commands.cpp',
	'src/virgl.cpp',
]

executable('gfx_virtio', src,
	dependencies : [ drm_core_dep, virtio_core_dep, svrctl_proto_dep ],
	install : true
)

install_data('gfx-virtio.yml', install_dir : server)
