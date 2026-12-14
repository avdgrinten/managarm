# other architectures would need different flags in the subproject and
# support in the bindings, but at least aarch64 should be doable
# there is an open PR for risc64 support, but apparently nvidia code would need
# cleanups because they assume riscv64 means running on GSP :^)
# https://github.com/NVIDIA/open-gpu-kernel-modules/pull/152

if host_machine.cpu_family() != 'x86_64'
	subdir_done()
endif

driver_src = files(
	'src/drm.cpp',
	'src/main.cpp',
	'src/utils.cpp',
	'src/sysdeps/nvkms.cpp',
	'src/sysdeps/nvlink.cpp',
	'src/sysdeps/os-interface.cpp',
	'src/sysdeps/libspdm.c',
)

libnvo = dependency('nvidia-open', method: 'pkg-config')
libnvo_modeset = dependency('nvidia-open-modeset', method: 'pkg-config')

executable('gfx_nvidia_open', driver_src,
	dependencies : [drm_core_dep, svrctl_proto_dep, libnvo, libnvo_modeset],
	include_directories : ['src'],
	cpp_args : ['-fno-operator-names'],
	install : true
)

install_data('gfx-nvidia-open.yml', install_dir : server)
