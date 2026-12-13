
#ifndef HEL_SYSCALLS_H
#define HEL_SYSCALLS_H

#include <stddef.h>
#include <hel.h>
#include <hel-types.h>
#include <hel-stubs.h>

extern inline __attribute__ (( always_inline )) HelError helLog(const enum HelLogSeverity severity, const char *string,
		size_t length) {
	return helSyscall3(kHelCallLog, severity, (HelWord)string, length);
};

extern inline __attribute__ (( always_inline )) void helPanic(const char *string,
		size_t length) {
	helSyscall2(kHelCallPanic, (HelWord)string, length);
	__builtin_trap();
};

extern inline __attribute__ (( always_inline )) HelError helNop() {
	return helSyscall0(kHelCallNop);
}

extern inline __attribute__ (( always_inline )) HelError helSubmitAsyncNop(
		HelHandle queueHandle, uintptr_t context) {
	return helSyscall2(kHelCallSubmitAsyncNop,
			(HelWord)queueHandle, (HelWord)context);
}

extern inline __attribute__ (( always_inline )) HelError helExtendHierarchy(HelHandle hierarchyHandle,
		const struct HelHierarchyParameters *params, HelHandle *handle) {
	HelWord handle_word;
	HelError error = helSyscall2_1(
		kHelCallExtendHierarchy, (HelWord)hierarchyHandle, (HelWord)params, &handle_word
	);
	*handle = (HelHandle)handle_word;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helQueryHierarchy(
		HelHandle hierarchyHandle, struct HelHierarchyStats *stats) {
	return helSyscall2(kHelCallQueryHierarchy, (HelWord)hierarchyHandle, (HelWord)stats);
};

extern inline __attribute__ (( always_inline )) HelError helCreateUniverse(HelHandle *handle) {
	HelWord handle_word;
	HelError error = helSyscall0_1(kHelCallCreateUniverse, &handle_word);
	*handle = (HelHandle)handle_word;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helTransferDescriptor(HelHandle handle,
		HelHandle universe_handle, uint32_t flags, uint32_t exposedRights, uint32_t requiredRights, HelHandle *out_handle) {
	HelWord hel_out_handle;
	HelError error = helSyscall5_1(kHelCallTransferDescriptor, (HelWord)handle,
			(HelWord)universe_handle, (HelWord)flags, (HelWord)exposedRights, (HelWord)requiredRights, &hel_out_handle);
	*out_handle = (HelHandle)hel_out_handle;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helDescriptorInfo(HelHandle handle,
		struct HelDescriptorInfo *info) {
	return helSyscall2(kHelCallDescriptorInfo, (HelWord)handle, (HelWord)info);
};

extern inline __attribute__ (( always_inline )) HelError helGetCredentials(HelHandle handle,
		uint32_t flags, char *credentials) {
	return helSyscall3(kHelCallGetCredentials, (HelWord)handle, (HelWord)flags,
			(HelWord)credentials);
};

extern inline __attribute__ (( always_inline )) HelError helCloseDescriptor(
		HelHandle universeHandle, HelHandle handle) {
	return helSyscall2(kHelCallCloseDescriptor, (HelWord)universeHandle, (HelWord)handle);
};

extern inline __attribute__ (( always_inline )) HelError helObtainHandle(
		int kind, HelHandle *handle) {
	HelWord helHandle;
	HelError error = helSyscall1_1(kHelCallObtainHandle, (HelWord)kind, &helHandle);
	*handle = (HelHandle)helHandle;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helCreateQueue(
		const struct HelQueueParameters *params, HelHandle *handle) {
	HelWord hel_handle;
	HelError error = helSyscall1_1(kHelCallCreateQueue, (HelWord)params, &hel_handle);
	*handle = (HelHandle)hel_handle;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helDriveQueue(HelHandle handle,
		uint32_t flags, uint32_t notifyMask) {
	return helSyscall3(kHelCallDriveQueue, (HelWord)handle, (HelWord)flags, (HelWord)notifyMask);
};

extern inline __attribute__ (( always_inline )) HelError helAlertQueue(HelHandle handle) {
	return helSyscall1(kHelCallAlertQueue, (HelWord)handle);
};

extern inline __attribute__ (( always_inline )) HelError helAllocateMemory(
	HelHandle hierarchy, size_t size, uint32_t flags, const struct HelAllocRestrictions *restrictions, HelHandle *handle
) {
	HelWord hel_handle;
	HelError error = helSyscall4_1(
		kHelCallAllocateMemory, (HelWord)hierarchy, (HelWord)size, (HelWord)flags, (HelWord)restrictions, &hel_handle
	);
	*handle = (HelHandle)hel_handle;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helCreateKcovBuffer(size_t size,
		HelHandle *handle) {
	HelWord hel_handle;
	HelError error = helSyscall1_1(kHelCallCreateKcovBuffer, (HelWord)size, &hel_handle);
	*handle = (HelHandle)hel_handle;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helEnableCoverage(HelHandle thread,
		HelHandle buffer, uint32_t mode) {
	return helSyscall3(kHelCallEnableCoverage, (HelWord)thread, (HelWord)buffer, (HelWord)mode);
};

extern inline __attribute__ (( always_inline )) HelError helDisableCoverage(HelHandle thread) {
	return helSyscall1(kHelCallDisableCoverage, (HelWord)thread);
};

extern inline __attribute__ (( always_inline )) HelError helCreateManagedMemory(HelHandle hierarchy,
		size_t size, uint32_t flags, HelHandle *backing_handle, HelHandle *frontal_handle) {
	HelWord back_handle;
	HelWord front_handle;
	HelError error = helSyscall3_2(kHelCallCreateManagedMemory, (HelWord)hierarchy, (HelWord)size,
			(HelWord)flags, &back_handle, &front_handle);
	*backing_handle = (HelHandle)back_handle;
	*frontal_handle = (HelHandle)front_handle;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helCreateSwapSpace(HelHandle hierarchy,
		uint32_t flags, HelHandle *backing_handle, HelHandle *swap_handle) {
	HelWord back_handle;
	HelWord space_handle;
	HelError error = helSyscall2_2(kHelCallCreateSwapSpace, (HelWord)hierarchy, (HelWord)flags,
			&back_handle, &space_handle);
	*backing_handle = (HelHandle)back_handle;
	*swap_handle = (HelHandle)space_handle;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helAllocateSwappableMemory(
		HelHandle hierarchy, HelHandle swap_space, size_t size, uint32_t flags, HelHandle *handle) {
	HelWord hel_handle;
	HelError error = helSyscall4_1(kHelCallAllocateSwappableMemory, (HelWord)hierarchy,
			(HelWord)swap_space, (HelWord)size, (HelWord)flags, &hel_handle);
	*handle = (HelHandle)hel_handle;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helCopyOnWrite(HelHandle hierarchy,
		HelHandle swapSpace, HelHandle memoryHandle, uintptr_t offset, size_t size,
		HelHandle *outHandle) {
	HelWord outWord;
	HelError error = helSyscall5_1(kHelCallCopyOnWrite, (HelWord)hierarchy, (HelWord)swapSpace,
			(HelWord)memoryHandle, (HelWord)offset, (HelWord)size, &outWord);
	*outHandle = (HelHandle)outWord;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helAccessPhysical(
	HelHandle accessHandle, uintptr_t physical, size_t size, uint32_t cachingMode, HelHandle *handle
) {
	HelWord outHandle;
	HelError error = helSyscall4_1(
		kHelCallAccessPhysical, (HelWord)accessHandle, (HelWord)physical, (HelWord)size, (HelWord)cachingMode, &outHandle
	);
	*handle = (HelHandle)outHandle;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helCreateIndirectMemory(
		size_t numSlots, HelHandle *handle) {
	HelWord helHandle;
	HelError error = helSyscall1_1(kHelCallCreateIndirectMemory,
			(HelWord)numSlots, &helHandle);
	*handle = (HelHandle)helHandle;
	return error;
}

extern inline __attribute__ (( always_inline )) HelError helAlterMemoryIndirection(
		HelHandle indirectHandle, size_t slotIndex,
		HelHandle memoryHandle, uintptr_t offset, size_t size) {
	HelError error = helSyscall5(kHelCallAlterMemoryIndirection,
			(HelWord)indirectHandle, (HelWord)slotIndex,
			(HelWord)memoryHandle, (HelWord)offset, (HelWord)size);
	return error;
}

extern inline __attribute__ (( always_inline )) HelError helCreateSliceView(HelHandle bundle,
		uintptr_t offset, size_t size, uint32_t flags, HelHandle *handle) {
	HelWord hel_handle;
	HelError error = helSyscall4_1(kHelCallCreateSliceView, (HelWord)bundle,
			(HelWord)offset, (HelWord)size, (HelWord)flags, &hel_handle);
	*handle = (HelHandle)hel_handle;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helCreateSpace(HelHandle *handle) {
	HelWord handle_word;
	HelError error = helSyscall0_1(kHelCallCreateSpace, &handle_word);
	*handle = (HelHandle)handle_word;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helAccessIommu(HelHandle accessHandle,
		uint32_t mode, uint64_t base, HelHandle *handle) {
	HelWord handle_word;
	HelError error = helSyscall3_1(kHelCallAccessIommu, (HelWord)accessHandle, (HelWord)mode,
			(HelWord)base, &handle_word);
	*handle = (HelHandle)handle_word;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helCreateDmaSpace(
		HelHandle iommuHandle, const struct HelDmaReservedRegion *regions, size_t numRegions,
		uint32_t flags, HelHandle *handle) {
	HelWord handle_word;
	HelError error = helSyscall4_1(kHelCallCreateDmaSpace, (HelWord)iommuHandle,
			(HelWord)regions, (HelWord)numRegions, (HelWord)flags, &handle_word);
	*handle = (HelHandle)handle_word;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helCreateVirtualizedSpace(HelHandle *handle) {
	HelWord handle_word;
	HelError error = helSyscall0_1(kHelCallCreateVirtualizedSpace, &handle_word);
	*handle = (HelHandle)handle_word;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helCreateVirtualizedCpu(HelHandle handle, HelHandle *out_handle) {
	HelWord handle_word;
	HelError error = helSyscall1_1(kHelCallCreateVirtualizedCpu, (HelWord)handle, &handle_word);
	*out_handle = (HelHandle)handle_word;
	return error;
}

extern inline __attribute__ (( always_inline )) HelError helRunVirtualizedCpu(HelHandle handle,
		const struct HelVmexitCompletion *completion, struct HelVmexitReason *exitInfo) {
	HelError error = helSyscall3(kHelCallRunVirtualizedCpu, (HelWord)handle, (HelWord)completion, (HelWord)exitInfo);
	return error;
}

extern inline __attribute__ (( always_inline )) HelError helAssertVirtualizedIrq(HelHandle handle, uint64_t irq, uint8_t level) {
	HelError error = helSyscall3(kHelCallAssertVirtualizedIrq, (HelWord)handle, (HelWord)irq, (HelWord)level);
	return error;
}

extern inline __attribute__ (( always_inline )) HelError helKickVirtualizedCpu(HelHandle handle) {
	HelError error = helSyscall1(kHelCallKickVirtualizedCpu, (HelWord)handle);
	return error;
}

extern inline __attribute__ (( always_inline )) HelError helGetRandomBytes(
		void *buffer, size_t wantedSize, size_t *actualSize) {
	HelWord outActualSize;
	HelError error = helSyscall2_1(kHelCallGetRandomBytes,
			(HelWord)buffer, (HelWord)wantedSize, &outActualSize);
	*actualSize = (size_t)outActualSize;
	return error;
}

extern inline __attribute__ (( always_inline )) HelError helMapMemory(HelHandle handle,
		HelHandle space, void *pointer, uintptr_t offset, size_t size, uint32_t flags,
		void **actual_pointer) {
	HelWord out_ptr;
	HelError error = helSyscall6_1(kHelCallMapMemory, (HelWord)handle, (HelWord)space,
			(HelWord)pointer, (HelWord)offset, (HelWord)size, (HelWord)flags, &out_ptr);
	*actual_pointer = (void *)out_ptr;
	return error;
};


extern inline __attribute__ (( always_inline )) HelError helUnmapMemory(HelHandle space,
		void *pointer, size_t size) {
	return helSyscall3(kHelCallUnmapMemory, (HelWord)space, (HelWord)pointer, (HelWord)size);
};


extern inline __attribute__ (( always_inline )) HelError helPointerPhysical(HelHandle space,
		const void *pointer, uintptr_t *physical) {
	HelWord handle_word;
	HelError error = helSyscall2_1(kHelCallPointerPhysical, (HelWord) space, (HelWord)pointer, &handle_word);
	*physical = (uintptr_t)handle_word;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helMemoryInfo(HelHandle handle,
		size_t *size) {
	HelWord handle_word;
	HelError error = helSyscall1_1(kHelCallMemoryInfo, (HelWord)handle, &handle_word);
	*size = (size_t)handle_word;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helUpdateMemory(HelHandle handle,
		int type, uintptr_t offset, size_t length) {
	return helSyscall4(kHelCallUpdateMemory, (HelWord)handle, (HelWord)type,
			(HelWord)offset, (HelWord)length);
};

extern inline __attribute__ (( always_inline )) HelError helLoadahead(HelHandle handle,
		uintptr_t offset, size_t length) {
	return helSyscall3(kHelCallLoadahead, (HelWord)handle, (HelWord)offset, (HelWord)length);
};

extern inline __attribute__ (( always_inline )) HelError helCreateThread(HelHandle hierarchy,
		HelHandle universe, HelHandle address_space, void *ip, void *sp, uint32_t flags,
		HelHandle *handle) {
	HelWord out_handle;
	HelError error = helSyscall6_1(kHelCallCreateThread, (HelWord)hierarchy, (HelWord)universe,
			(HelWord)address_space, (HelWord)ip, (HelWord)sp, (HelWord)flags, &out_handle);
	*handle = (HelHandle)out_handle;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helQueryThreadStats(HelHandle handle,
		struct HelThreadStats *stats) {
	return helSyscall2(kHelCallQueryThreadStats, (HelWord)handle, (HelWord)stats);
};

extern inline __attribute__ (( always_inline )) HelError helYield() {
	return helSyscall0(kHelCallYield);
};

extern inline __attribute__ (( always_inline )) HelError helSetPriority(HelHandle handle,
		int priority) {
	return helSyscall2(kHelCallSetPriority, (HelWord)handle, (HelWord)priority);
};

extern inline __attribute__ (( always_inline )) HelError helKillThread(HelHandle handle) {
	return helSyscall1(kHelCallKillThread, (HelWord)handle);
};

extern inline __attribute__ (( always_inline )) HelError helInterruptThread(HelHandle handle) {
	return helSyscall1(kHelCallInterruptThread, (HelWord)handle);
};

extern inline __attribute__ (( always_inline )) HelError helResume(HelHandle handle) {
	return helSyscall1(kHelCallResume, (HelWord)handle);
};

extern inline __attribute__ (( always_inline )) HelError helLoadRegisters(HelHandle handle,
		int set, void *image) {
	return helSyscall3(kHelCallLoadRegisters, (HelWord)handle, (HelWord)set, (HelWord)image);
};

extern inline __attribute__ (( always_inline )) HelError helStoreRegisters(HelHandle handle,
		int set, const void *image) {
	return helSyscall3(kHelCallStoreRegisters, (HelWord)handle, (HelWord)set, (HelWord)image);
};

extern inline __attribute__ (( always_inline )) HelError helWriteFsBase(void *pointer) {
	return helSyscall1(kHelCallWriteFsBase, (HelWord)pointer);
};

extern inline __attribute__ (( always_inline )) HelError helReadFsBase(void **pointer) {
	HelWord pointer_word;
	HelError error = helSyscall0_1(kHelCallReadFsBase, &pointer_word);
	*pointer = (void *)pointer_word;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helWriteGsBase(void *pointer) {
	return helSyscall1(kHelCallWriteGsBase, (HelWord)pointer);
};

extern inline __attribute__ (( always_inline )) HelError helReadGsBase(void **pointer) {
	HelWord pointer_word;
	HelError error = helSyscall0_1(kHelCallReadGsBase, &pointer_word);
	*pointer = (void *)pointer_word;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helGetCurrentCpu(int *cpu) {
	HelWord cpu_word;
	HelError error = helSyscall0_1(kHelCallGetCurrentCpu, &cpu_word);
	*cpu = (int)cpu_word;
	return error;
}

extern inline __attribute__ (( always_inline )) HelError helGetClock(uint64_t *counter) {
	HelWord handle_word;
	HelError error = helSyscall0_1(kHelCallGetClock, &handle_word);
	*counter = (uint64_t)handle_word;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helCreateStream(HelHandle *lane1,
		HelHandle *lane2, uint32_t attach_credentials) {
	HelWord out_lane1;
	HelWord out_lane2;
	HelError error = helSyscall1_2(kHelCallCreateStream, attach_credentials, &out_lane1, &out_lane2);
	*lane1 = (HelHandle)out_lane1;
	*lane2 = (HelHandle)out_lane2;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helShutdownLane(HelHandle handle) {
	return helSyscall1(kHelCallShutdownLane, (HelWord)handle);
};

extern inline __attribute__ (( always_inline )) HelError helFutexWait(int *pointer,
		int expected, int64_t deadline) {
	return helSyscall3(kHelCallFutexWait, (HelWord)pointer, (HelWord)expected,
			(HelWord)deadline);
};

extern inline __attribute__ (( always_inline )) HelError helFutexWake(int *pointer, unsigned int count) {
	return helSyscall2(kHelCallFutexWake, (HelWord)pointer, count);
};

extern inline __attribute__ (( always_inline )) HelError helCreateOneshotEvent(HelHandle *handle) {
	HelWord handle_word;
	HelError error = helSyscall0_1(kHelCallCreateOneshotEvent, &handle_word);
	*handle = (HelHandle)handle_word;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helCreateBitsetEvent(HelHandle *handle) {
	HelWord handle_word;
	HelError error = helSyscall0_1(kHelCallCreateBitsetEvent, &handle_word);
	*handle = (HelHandle)handle_word;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helCreateSequencedEvent(
		HelHandle *waitHandle, HelHandle *raiseHandle) {
	HelWord out_wait;
	HelWord out_raise;
	HelError error = helSyscall0_2(kHelCallCreateSequencedEvent, &out_wait, &out_raise);
	*waitHandle = (HelHandle)out_wait;
	*raiseHandle = (HelHandle)out_raise;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helRaiseEvent(HelHandle handle) {
	return helSyscall1(kHelCallRaiseEvent, (HelWord)handle);
};

extern inline __attribute__ (( always_inline )) HelError helAccessIrq(
	HelHandle accessHandle, uint32_t mode, uint64_t controller, uint64_t index,
	const char *name, HelHandle *handle
) {
	HelWord outHandle;
	HelError error = helSyscall5_1(
		kHelCallAccessIrq, (HelWord)accessHandle, (HelWord)mode, (HelWord)controller,
		(HelWord)index, (HelWord)name, &outHandle
	);
	*handle = (HelHandle)outHandle;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helHandleIrq(HelHandle pin_handle,
		HelHandle *handle) {
	HelWord handle_word;
	HelError error = helSyscall1_1(kHelCallHandleIrq, (HelWord)pin_handle, &handle_word);
	*handle = (HelHandle)handle_word;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helConfigureIrq(HelHandle pin_handle,
		uint32_t trigger, uint32_t polarity) {
	return helSyscall3(kHelCallConfigureIrq, (HelWord)pin_handle, (HelWord)trigger,
			(HelWord)polarity);
};

extern inline __attribute__ (( always_inline )) HelError helQueryMsiInfo(HelHandle pin_handle,
		struct HelMsiInfo *info) {
	return helSyscall2(kHelCallQueryMsiInfo, (HelWord)pin_handle, (HelWord)info);
};

extern inline __attribute__ (( always_inline )) HelError helAcknowledgeIrq(HelHandle handle,
		uint32_t flags, uint64_t sequence) {
	return helSyscall3(kHelCallAcknowledgeIrq, (HelWord)handle, (HelWord)flags,
			(HelWord)sequence);
};

extern inline __attribute__ (( always_inline )) HelError helAutomateIrq(HelHandle handle,
		uint32_t flags, HelHandle kernlet) {
	return helSyscall3(kHelCallAutomateIrq, (HelWord)handle, (HelWord)flags,
			(HelWord)kernlet);
};

extern inline __attribute__ (( always_inline )) HelError helAccessIo(
	HelHandle accessHandle, const uintptr_t *portArray, size_t numPorts, HelHandle *handle
) {
	HelWord outHandle;
	HelError error = helSyscall3_1(
		kHelCallAccessIo, (HelWord)accessHandle, (HelWord)portArray, (HelWord) numPorts, &outHandle
	);
	*handle = (HelHandle)outHandle;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helEnableIo(HelHandle handle) {
	return helSyscall1(kHelCallEnableIo, (HelWord)handle);
};

extern inline __attribute__ (( always_inline )) HelError helBindKernlet(HelHandle handle,
		const union HelKernletData *data, size_t num_data, HelHandle *bound_handle) {
	HelWord handle_word;
	HelError error = helSyscall3_1(kHelCallBindKernlet, (HelWord)handle,
			(HelWord)data, (HelWord)num_data, &handle_word);
	*bound_handle = (HelHandle)handle_word;
	return error;
};

extern inline __attribute__ (( always_inline )) HelError helGetAffinity(HelHandle handle,
		uint8_t *mask, size_t size, size_t *actualSize) {
	return helSyscall4(kHelCallGetAffinity, (HelWord)handle,
			(HelWord)mask, (HelWord)size, (HelWord)actualSize);
};

extern inline __attribute__ (( always_inline )) HelError helSetAffinity(HelHandle handle,
		uint8_t *mask, size_t size) {
	return helSyscall3(kHelCallSetAffinity, (HelWord)handle,
			(HelWord)mask, (HelWord)size);
};

extern inline __attribute__ (( always_inline )) HelError helQueryRegisterInfo(int set,
		struct HelRegisterInfo *info) {
	return helSyscall2(kHelCallQueryRegisterInfo, (HelWord)set, (HelWord)info);
};

extern inline __attribute__ (( always_inline )) HelError helCreateToken(HelHandle *handle) {
	HelWord handleWord;
	HelError error = helSyscall0_1(kHelCallCreateToken, &handleWord);
	*handle = (HelHandle)handleWord;
	return error;
}

#endif // HEL_SYSCALLS_H

