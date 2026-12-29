src = [
	'src/ip/arp.cpp',
	'src/ip/checksum.cpp',
	'src/ip/icmp.cpp',
	'src/ip/ip4.cpp',
	'src/ip/tcp4.cpp',
	'src/ip/udp4.cpp',
	'src/main.cpp',
	'src/nic.cpp',
	'src/phy/phy.cpp',
	'src/phy/generic.cpp',
	'src/phy/realtek.cpp',
	'src/phy/broadcom.cpp',
	'src/raw.cpp',
	'src/netlink/netlink.cpp',
	'src/netlink/packets.cpp',
	'src/netlink/queries.cpp',
	'src/wlan/association.cpp',
	'src/wlan/authentication.cpp',
	'src/wlan/link.cpp',
	'src/wlan/packet.cpp',
	'src/wlan/scan.cpp',
]

inc = [ 'include', 'src' ]

dep = [ fs_proto_dep, mbus_proto_dep, svrctl_proto_dep, nic_virtio_dep,
	nic_usb_net_dep, nic_rtl8168_dep, nic_bcmgenet_dep, core_dep ]

if host_machine.cpu_family() == 'x86_64'
	dep += nic_freebsd_e1000_dep
	dep += nic_igc_dep
elif host_machine.cpu_family() == 'riscv64'
	dep += nic_k1x_emac_dep
endif

executable('netserver', src,
	dependencies : dep,
	include_directories : inc,
	install : true
)

install_data('netserver.yml', install_dir : server)
