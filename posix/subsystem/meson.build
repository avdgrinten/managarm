posix_bragi = cxxbragi.process(protos/'posix/posix.bragi')
devserver_bragi = cxxbragi.process(protos/'posix/devserver.bragi')

src = [
	'src/cgroupfs.cpp',
	'src/clocks.cpp',
	'src/coredump.cpp',
	'src/devserver.cpp',
	'src/device.cpp',
	'src/devices/full.cpp',
	'src/devices/helout.cpp',
	'src/devices/kmsg.cpp',
	'src/devices/null.cpp',
	'src/devices/random.cpp',
	'src/devices/tty.cpp',
	'src/devices/tty0.cpp',
	'src/devices/ttyn.cpp',
	'src/devices/urandom.cpp',
	'src/devices/zero.cpp',
	'src/epoll.cpp',
	'src/eventfd.cpp',
	'src/exec.cpp',
	'src/extern_fs.cpp',
	'src/extern_socket.cpp',
	'src/fifo.cpp',
	'src/file.cpp',
	'src/fs.cpp',
	'src/gdbserver.cpp',
	'src/inotify.cpp',
	'src/interval-timer.cpp',
	'src/link-rc.cpp',
	'src/main.cpp',
	'src/memfd.cpp',
	'src/net.cpp',
	'src/netlink/nl-socket.cpp',
	'src/netlink/nlctrl.cpp',
	'src/netlink/uevent.cpp',
	'src/observations.cpp',
	'src/oom.cpp',
	'src/ostrace.cpp',
	'src/pidfd.cpp',
	'src/process.cpp',
	'src/procfs.cpp',
	'src/pts.cpp',
	'src/requests.cpp',
	'src/requests/common.cpp',
	'src/requests/process.cpp',
	'src/requests/filesystem.cpp',
	'src/requests/memory.cpp',
	'src/requests/socket.cpp',
	'src/requests/timer.cpp',
	'src/requests/special-files.cpp',
	'src/requests/system.cpp',
	'src/requests/fd.cpp',
	'src/requests/uid-gid.cpp',
	'src/signalfd.cpp',
	'src/swap.cpp',
	'src/timerfd.cpp',
	'src/tmp_fs.cpp',
	'src/un-socket.cpp',
	'src/util.cpp',
	'src/vfs.cpp',
	'src/vsock.cpp',
	posix_bragi,
	devserver_bragi
]

posix_args = []
if kcov
	src += files('src/coverage.cpp', 'src/devices/kcov.cpp')
	posix_args += [
		'-DPOSIX_HAS_KCOV',
		'-fsanitize-coverage=trace-pc,trace-cmp'
	]
endif

executable('posix-subsystem', src,
	cpp_args : posix_args,
	dependencies : [ mbus_proto_dep, fs_proto_dep, posix_extra_dep, clock_proto_dep, kerncfg_proto_dep, hw_proto_dep, ostrace_proto_dep, frigg, core_dep, swap_proto_dep ],
	install : true
)

custom_target('posix-subsystem-server',
	command : [bakesvr, '-o', '@OUTPUT@', '@INPUT@'],
	output : 'posix-subsystem.bin',
	input : 'posix-subsystem.yml',
	install : true,
	install_dir : server
)
