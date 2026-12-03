/* Sample code for /dev/kvm API
 *
 * Copyright (c) 2015 Intel Corporation
 * Author: Josh Triplett <josh@joshtriplett.org>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

// Tests /dev/kvm (i.e., kvmserver). Based on the sample code from LWN's "Using the KVM API"
// (https://lwn.net/Articles/658512/), with the following changes:
// * kvmserver requires the split irqchip (the local APIC is in the kernel).
// * The kernel handles HLT (the vCPU waits for an interrupt), so the guests signal that they
//   are done with an OUT to portDone instead of HLT.

#include <err.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <functional>

namespace {

// Ports that the guests use to talk to the VMM.
constexpr uint16_t portSerial = 0x3f8;
constexpr uint16_t portDone = 0x501;

// The guests run in real mode; their code starts at the second page frame.
constexpr uint64_t memorySize = 0x2000;
constexpr uint64_t codeAddress = 0x1000;

struct Vm {
	int kvm;
	int vmfd;
	int vcpufd;
	uint8_t *mem;
	struct kvm_run *run;
	size_t runSize;
};

Vm createVm(const uint8_t *code, size_t codeSize) {
	Vm vm;
	int ret;

	vm.kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (vm.kvm == -1)
		err(1, "/dev/kvm");

	/* Make sure we have the stable version of the API */
	ret = ioctl(vm.kvm, KVM_GET_API_VERSION, NULL);
	if (ret == -1)
		err(1, "KVM_GET_API_VERSION");
	if (ret != 12)
		errx(1, "KVM_GET_API_VERSION %d, expected 12", ret);

	vm.vmfd = ioctl(vm.kvm, KVM_CREATE_VM, (unsigned long)0);
	if (vm.vmfd == -1)
		err(1, "KVM_CREATE_VM");

	// kvmserver only supports the split irqchip: the local APIC is in the kernel.
	struct kvm_enable_cap cap = {};
	cap.cap = KVM_CAP_SPLIT_IRQCHIP;
	cap.args[0] = 24;
	ret = ioctl(vm.vmfd, KVM_ENABLE_CAP, &cap);
	if (ret == -1)
		err(1, "KVM_ENABLE_CAP(KVM_CAP_SPLIT_IRQCHIP)");

	/* Allocate guest memory: the real-mode IVT in the first page, the code in the second. */
	vm.mem = static_cast<uint8_t *>(mmap(nullptr, memorySize, PROT_READ | PROT_WRITE,
			MAP_SHARED | MAP_ANONYMOUS, -1, 0));
	if (vm.mem == MAP_FAILED)
		err(1, "allocating guest memory");
	memcpy(vm.mem + codeAddress, code, codeSize);

	struct kvm_userspace_memory_region region = {
		.slot = 0,
		.guest_phys_addr = 0,
		.memory_size = memorySize,
		.userspace_addr = (uint64_t)vm.mem,
	};
	ret = ioctl(vm.vmfd, KVM_SET_USER_MEMORY_REGION, &region);
	if (ret == -1)
		err(1, "KVM_SET_USER_MEMORY_REGION");

	vm.vcpufd = ioctl(vm.vmfd, KVM_CREATE_VCPU, (unsigned long)0);
	if (vm.vcpufd == -1)
		err(1, "KVM_CREATE_VCPU");

	/* Map the shared kvm_run structure and following data. */
	ret = ioctl(vm.kvm, KVM_GET_VCPU_MMAP_SIZE, NULL);
	if (ret == -1)
		err(1, "KVM_GET_VCPU_MMAP_SIZE");
	size_t mmap_size = ret;
	vm.runSize = mmap_size;
	if (mmap_size < sizeof(*vm.run))
		errx(1, "KVM_GET_VCPU_MMAP_SIZE unexpectedly small");
	vm.run = static_cast<struct kvm_run *>(
			mmap(nullptr, mmap_size, PROT_READ | PROT_WRITE, MAP_SHARED, vm.vcpufd, 0));
	if (vm.run == MAP_FAILED)
		err(1, "mmap vcpu");

	/* Initialize CS, DS and ES to point at 0, via a read-modify-write of sregs. */
	struct kvm_sregs sregs;
	ret = ioctl(vm.vcpufd, KVM_GET_SREGS, &sregs);
	if (ret == -1)
		err(1, "KVM_GET_SREGS");
	sregs.cs.base = 0;
	sregs.cs.selector = 0;
	sregs.ds.base = 0;
	sregs.ds.selector = 0;
	sregs.es.base = 0;
	sregs.es.selector = 0;
	ret = ioctl(vm.vcpufd, KVM_SET_SREGS, &sregs);
	if (ret == -1)
		err(1, "KVM_SET_SREGS");

	/* Initialize registers: instruction pointer for our code, addends, a stack at the
	 * top of guest memory, and initial flags required by x86 architecture. */
	struct kvm_regs regs = {
		.rax = 2,
		.rbx = 2,
		.rsp = memorySize,
		.rip = codeAddress,
		.rflags = 0x2,
	};
	ret = ioctl(vm.vcpufd, KVM_SET_REGS, &regs);
	if (ret == -1)
		err(1, "KVM_SET_REGS");

	return vm;
}

void destroyVm(Vm &vm) {
	munmap(vm.run, vm.runSize);
	munmap(vm.mem, memorySize);
	close(vm.vcpufd);
	close(vm.vmfd);
	close(vm.kvm);
}

// Runs the guest until it writes to portDone. Exits that the test expects are passed to
// `handle`, which returns false for unexpected exits.
void runVm(Vm &vm, std::function<bool(struct kvm_run *)> handle) {
	/* Repeatedly run code and handle VM exits. */
	while (1) {
		int ret = ioctl(vm.vcpufd, KVM_RUN, NULL);
		if (ret == -1)
			err(1, "KVM_RUN");
		struct kvm_run *run = vm.run;
		switch (run->exit_reason) {
		case KVM_EXIT_IO:
			if (run->io.direction == KVM_EXIT_IO_OUT && run->io.port == portDone)
				return;
			if (!handle(run))
				errx(1, "unhandled KVM_EXIT_IO: port 0x%x, direction %d, size %d, count %d",
						run->io.port, run->io.direction, run->io.size, run->io.count);
			break;
		case KVM_EXIT_FAIL_ENTRY:
			errx(1, "KVM_EXIT_FAIL_ENTRY: hardware_entry_failure_reason = 0x%llx",
					(unsigned long long)run->fail_entry.hardware_entry_failure_reason);
		case KVM_EXIT_INTERNAL_ERROR:
			errx(1, "KVM_EXIT_INTERNAL_ERROR: suberror = 0x%x", run->internal.suberror);
		default:
			errx(1, "exit_reason = 0x%x", run->exit_reason);
		}
	}
}

uint8_t *ioData(struct kvm_run *run) {
	return reinterpret_cast<uint8_t *>(run) + run->io.data_offset;
}

bool isOut(struct kvm_run *run, uint16_t port) {
	return run->exit_reason == KVM_EXIT_IO && run->io.direction == KVM_EXIT_IO_OUT
			&& run->io.size == 1 && run->io.port == port && run->io.count == 1;
}

// The sample from LWN: the guest adds AL and BL and prints the result.
void testPortIo() {
	const uint8_t code[] = {
		0xba, 0xf8, 0x03, /* mov $0x3f8, %dx */
		0x00, 0xd8,       /* add %bl, %al */
		0x04, '0',        /* add $'0', %al */
		0xee,             /* out %al, (%dx) */
		0xb0, '\n',       /* mov $'\n', %al */
		0xee,             /* out %al, (%dx) */
		0xba, 0x01, 0x05, /* mov $portDone, %dx */
		0xee,             /* out %al, (%dx) */
	};
	Vm vm = createVm(code, sizeof(code));
	char output[3] = {};
	size_t length = 0;
	runVm(vm, [&](struct kvm_run *run) {
		if (!isOut(run, portSerial) || length >= sizeof(output) - 1)
			return false;
		output[length++] = *ioData(run);
		return true;
	});
	if (strcmp(output, "4\n") != 0)
		errx(1, "testPortIo: guest printed \"%s\", expected \"4\\n\"", output);
	destroyVm(vm);
	puts("testPortIo: OK");
}

} // namespace

int main(void) {
	testPortIo();
	puts("kvm-test: all tests passed");
	return 0;
}
