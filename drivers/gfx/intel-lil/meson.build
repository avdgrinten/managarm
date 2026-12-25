if host_machine.cpu_family() != 'x86_64'
	subdir_done()
endif

lil_dep = dependency('lil', method: 'pkg-config')

src = files(
	'src/address-space.cpp',
	'src/compression.cpp',
	'src/engine-context.cpp',
	'src/exec-queue.cpp',
	'src/gfx.cpp',
	'src/gt.cpp',
	'src/guc-channel.cpp',
	'src/main.cpp',
	'src/imports.cpp',
	'src/page-tables.cpp',
	'src/submission.cpp',
	'src/work-queue.cpp',
	'src/xe-ioctls.cpp',
)

executable('gfx_intel_lil', src,
	dependencies : [ drm_core_dep, lil_dep, svrctl_proto_dep ],
	install : true
)

install_data('gfx-intel-lil.yml', install_dir : server)
