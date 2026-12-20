#!/usr/bin/python3

import argparse
import glob
import json
import os
import stat
import struct

parser = argparse.ArgumentParser(description = 'Generate a managarm initrd')
parser.add_argument('-t', '--triple', dest = 'arch',
		choices = ['x86_64-managarm', 'aarch64-managarm', 'riscv64-managarm'], default = 'x86_64-managarm',
		help = 'Target system triple (default: x86_64-managarm)')
parser.add_argument('--sysroot', type=str, default='/')
parser.add_argument('-o', '--out', type=str, default='initrd.cpio')

args = parser.parse_args()

# Servers that are started by thor or by posix-init before the root file system is mounted.
servers = [
	'freya',
	'sif', 'swapserver', 'dmalog', 'kernletcc', 'posix-devserver', 'clocktracker', 'mbus',
	'netserver', 'posix-subsystem', 'tty-virtio-console',
	'xhci', 'virtio-block', 'block-ahci', 'block-nvme', 'usb-storage',
]
if args.arch == 'x86_64-managarm':
	servers += ['ehci', 'uhci', 'block-ata', 'uart']

# Programs that are not started from a server description.
programs = ['/usr/bin/posix-init', '/usr/bin/runsvr']

# Maps paths in the initrd to paths in the sysroot.
file_dict = {'thor': 'usr/managarm/bin/thor'}

def add_file(path):
	path = path.lstrip('/')
	file_dict[path] = path

PT_LOAD = 1
PT_DYNAMIC = 2
PT_INTERP = 3

DT_NULL = 0
DT_NEEDED = 1
DT_STRTAB = 5

# Returns the interpreter (PT_INTERP) and the needed libraries (DT_NEEDED) of an ELF file.
# Only 64-bit little-endian files are supported, which covers all architectures of Managarm.
def elf_deps(path):
	with open(os.path.join(args.sysroot, path.lstrip('/')), 'rb') as f:
		data = f.read()
	if data[:6] != b'\x7fELF\x02\x01':
		raise RuntimeError(f'{path} is not a 64-bit little-endian ELF file')

	def read_string(offset):
		return data[offset:data.index(b'\0', offset)].decode()

	# Walk the program headers (Elf64_Phdr).
	(e_phoff,) = struct.unpack_from('<Q', data, 0x20)
	e_phentsize, e_phnum = struct.unpack_from('<HH', data, 0x36)
	interp = None
	dynamic = None
	loads = []
	for i in range(e_phnum):
		p_type, _p_flags, p_offset, p_vaddr, _p_paddr, p_filesz = struct.unpack_from(
				'<IIQQQQ', data, e_phoff + i * e_phentsize)
		if p_type == PT_LOAD:
			loads.append((p_offset, p_vaddr, p_filesz))
		elif p_type == PT_INTERP:
			interp = read_string(p_offset)
		elif p_type == PT_DYNAMIC:
			dynamic = (p_offset, p_filesz)

	if dynamic is None:
		return interp, []

	# Walk the dynamic section (Elf64_Dyn).
	strtab_vaddr = None
	needed_offsets = []
	dynamic_offset, dynamic_size = dynamic
	for offset in range(dynamic_offset, dynamic_offset + dynamic_size, 16):
		d_tag, d_val = struct.unpack_from('<qQ', data, offset)
		if d_tag == DT_NULL:
			break
		elif d_tag == DT_NEEDED:
			needed_offsets.append(d_val)
		elif d_tag == DT_STRTAB:
			strtab_vaddr = d_val

	if not needed_offsets:
		return interp, []

	# DT_STRTAB is a virtual address, translate it to a file offset.
	for p_offset, p_vaddr, p_filesz in loads:
		if p_vaddr <= strtab_vaddr < p_vaddr + p_filesz:
			strtab = p_offset + (strtab_vaddr - p_vaddr)
			break
	else:
		raise RuntimeError(f'{path}: DT_STRTAB is not backed by the file')

	return interp, [read_string(strtab + offset) for offset in needed_offsets]

# Returns the path of a library, following mlibc's default search paths.
# Symlinks in the directory (e.g., /lib -> usr/lib) are resolved such that each library
# is only added once, but the file name is kept since the dynamic linker opens it by name.
def find_library(name, needed_by):
	for directory in ['/lib', '/lib64', '/usr/lib', '/usr/lib64']:
		host_directory = os.path.join(args.sysroot, directory.lstrip('/'))
		if not os.path.isfile(os.path.join(host_directory, name)):
			continue
		real_directory = os.path.relpath(os.path.realpath(host_directory),
				os.path.realpath(args.sysroot))
		return os.path.join(real_directory, name)
	raise RuntimeError(f'Could not find {name} (needed by {needed_by})')

# The dynamic linker is already loaded when libraries request it by name.
interp_names = set()

# Adds a program and the libraries that it needs.
def add_program(path):
	if path.lstrip('/') in file_dict:
		return
	interp, needed = elf_deps(path)
	add_file(path)
	if interp:
		add_file(interp)
		interp_names.add(os.path.basename(interp))
	for name in needed:
		if name not in interp_names:
			add_program(find_library(name, path))

for name in servers:
	desc_path = f'usr/lib/managarm/server/{name}'
	add_file(desc_path + '.bin')
	with open(os.path.join(args.sysroot, desc_path + '.json')) as f:
		desc = json.load(f)
	for pattern in desc['files']:
		if not any(c in pattern for c in '*?['):
			add_file(pattern)
			continue
		matches = glob.glob(os.path.join(args.sysroot, pattern.lstrip('/')), recursive=True)
		if not matches:
			print(f'gen-initrd: Warning: {pattern} does not match any files')
		for match in matches:
			if os.path.isfile(match):
				add_file(os.path.relpath(match, args.sysroot))

for path in programs:
	add_program(path)

# Add the directories that contain the files.
dirs = set()
for path in file_dict:
	while (path := os.path.dirname(path)):
		dirs.add(path)

# Write the archive in the newc format using fixed metadata for reproducibility.

def write_entry(f, inode, name, mode, num_links, data=b''):
	encoded_name = name.encode() + b'\0'
	if len(data) > 0xFFFFFFFF:
		raise RuntimeError(f'{name} is too large for the newc format')

	fields = (inode, mode, 0, 0, num_links, 0, len(data), 0, 0, 0, 0, len(encoded_name), 0)
	encoded_fields = [f'{field:08X}'.encode('ascii') for field in fields]
	assert all(len(field) == 8 for field in encoded_fields)
	header = b'070701' + b''.join(encoded_fields)

	f.write(header)
	f.write(encoded_name)
	f.write(bytes(-(len(header) + len(encoded_name)) % 4))
	f.write(data)
	f.write(bytes(-len(data) % 4))

temp_out = args.out + '.tmp'

with open(temp_out, 'wb') as f:
	for inode, rel_path in enumerate(sorted(dirs | file_dict.keys()), start=1):
		if rel_path in dirs:
			write_entry(f, inode, rel_path, stat.S_IFDIR | 0o755, 2)
		else:
			source_path = os.path.join(args.sysroot, file_dict[rel_path])
			with open(source_path, 'rb') as source:
				write_entry(f, inode, rel_path, stat.S_IFREG | 0o755, 1, source.read())

	write_entry(f, 0, 'TRAILER!!!', 0, 1)

# A failed run must not leave a truncated archive in place of a working one.
os.replace(temp_out, args.out)
