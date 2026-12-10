# Overview

Managarm is a microkernel-based operating system. Layout of this repository:

- `kernel/`: the Thor microkernel (`kernel/thor/`) and its pre-kernel Eir (`kernel/eir/`).
- `hel/`: the syscall interface (`hel.h`) and its C++ wrappers (`helix/`).
- `protocols/`: IPC protocols between servers, mostly defined in bragi.
- `posix/`: the POSIX subsystem server (`posix/subsystem/`), its early init task (`posix/init`) and device/sysfs manager (`posix/devserver`).
- `mbus/`: the discovery bus through which drivers and servers find each other.
- `core/`, `drivers/`: shared driver libraries (e.g. `core/drm`, `core/virtio`) and device drivers.
- `servers/`: other servers (e.g. `netserver`, `kvmserver`, `swapserver`).
- `rust/`: Rust bindings (`hel`, `managarm`).
- `sif/`: the Rust ACPI/PCI server.
- `testsuites/`: kernel and POSIX tests.

## Related repositories

Managarm is usually built as part of bootstrap-managarm, the paths below assume this layout.

* Managarm's C library mlibc is at `../mlibc/`.
* The frigg C++ helper library (namespace `frg::`) is at `../ports/frigg/`.
* libasync (namespace `async::`) provides C++26-like sender/receiver infrastructure and asynchronous algorithms and adapters.
  It is at `../ports/libasync/`.
* libarch (namespace `arch::`) provides helpers for architecture specific memory barriers, cache flushes and DMA.
  It is at `../ports/libarch/`.
* libsmarter (namespace `smarter::`) provides the reference-counted pointers used throughout thor.
  It is at `../ports/libsmarter/`.
* bragi is the IDL compiler that generates the message types in `protocols/`.
  It is at `../ports/bragi/`.
* The xbstrap recipes (dependencies, build flags) are in bootstrap-managarm's `../bootstrap.d/`.

`../` (i.e., bootstrap-managarm's source directory) and `../../` (which usually also contains build directories) are very large.
Do not search through them unless changes outside of the repositories above are evidently needed.

## Building

Packages are built with xbstrap in the build directory (e.g., `../../build` or `../../x86_64-build`):

```
xbstrap install --rebu managarm-kernel     # the kernel (except for UEFI binaries)
xbstrap install --rebu managarm-system     # userspace
xbstrap install --rebu managarm-system-rs  # Rust userspace
```

Do not invoke ninja or meson in bootstrap-managarm build directories directly,
and do not compile with host compilers (not even for synatx only checks):
neither matches bootstrap-managarm's containerized environment, so a passing check proves nothing about the real build.
To verify a commit, check it out and run the appropriate `xbstrap install --rebu`.

## Testing

To boot-test a change, refresh the disk image and boot it in QEMU (from the build directory):

```
xbstrap run make-image-rootless
../src/scripts/vm-util.py qemu --no-display --timeout <seconds>
```

Freshly built packages only reach the image through `make-image-rootless`,
so run it before testing if a package was rebuilt.
Always set a timeout in case the boot gets stuck (booting with KVM takes less than a minute).
If the disk image becomes corrupted due to a prior crash without sync, regenerate it via `xbstrap run remake-image`.
For non-interactive runs (on x86_64 only), add `--ci-script '<bash commands>'`:
the script runs inside the guest after boot and `vm-util.py` exits with its exit code.

To debug, `vm-util.py gdb --qemu` attaches gdb to QEMU's gdbstub with Thor's symbols loaded.
`--kernel` and `--posix` instead attach to the GDB servers that thor and posix start for crashed servers and POSIX processes, respectively.

## Commit messages

```
<module>: <A sentence describing what was changed>
```

Modules describe where the change is made, e.g. `thor`, `eir`, `hel`, `posix`,
`protocols/fs`, `drivers/xhci`, `kernel-tests`.
If a commit spans multiple modules, list them separated by commas, e.g. `thor, hel: Add helFoo`.

Commit messages must be a single subject line -- no blank line, no body paragraphs, no bullet lists.
Keep the commit line short and let the diff speak for itself.
The only thing allowed below the subject is the `Assisted-by:` trailer (separated by one blank line):

```
eir, thor: Pass the ACPI RSDP via an ELF note

Assisted-by: Claude Code (Opus 5.5)
```

Use the model that authored the commit (e.g. `Claude Code (Opus 5.5)`).
Only deviate from the one-line rule if the user explicitly asks for a longer message.

## Commit structure

- Each commit addresses one specific concern.
  If reasonable, split a diff that touches multiple subsystems into one commit per subsystem.
- Commits must be self-contained: each commit must build on its own.
- Keep the history linear: no merge commits.
