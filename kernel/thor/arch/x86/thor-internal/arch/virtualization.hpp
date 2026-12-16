#pragma once

#include <hel.h>

#include <frg/optional.hpp>

#include <thor-internal/arch/vlapic.hpp>
#include <thor-internal/virtualization.hpp>

namespace thor {

namespace x86_virt {

constexpr uint64_t XCR0_X87 = 1 << 0;
constexpr uint64_t XCR0_SSE = 1 << 1;
constexpr uint64_t XCR0_AVX = 1 << 2;
constexpr uint64_t XCR0_AVX512 = 7 << 5; // Opmask, ZMM_Hi256 and Hi16_ZMM.

constexpr uint64_t CR0_PE = UINT64_C(1) << 0;
constexpr uint64_t CR0_TS = UINT64_C(1) << 3;
constexpr uint64_t CR0_ET = UINT64_C(1) << 4;
constexpr uint64_t CR0_NW = UINT64_C(1) << 29;
constexpr uint64_t CR0_CD = UINT64_C(1) << 30;
constexpr uint64_t CR0_PG = UINT64_C(1) << 31;
constexpr uint64_t CR4_PAE = UINT64_C(1) << 5;
constexpr uint64_t CR4_MCE = UINT64_C(1) << 6;
constexpr uint64_t CR4_LA57 = UINT64_C(1) << 12;
constexpr uint64_t CR4_PCIDE = UINT64_C(1) << 17;
constexpr uint64_t CR4_OSXSAVE = UINT64_C(1) << 18;
constexpr uint64_t EFER_LME = UINT64_C(1) << 8;
constexpr uint64_t EFER_LMA = UINT64_C(1) << 10;

// CR4 bits that the guest can set (on VMX, without exits). Unlike e.g., PKE, KL, UINTR, CET or
// FRED, these features have no state that we would have to switch on entries and exits.
constexpr uint64_t cr4GuestOwned = (UINT64_C(1) << 0) // VME.
		| (UINT64_C(1) << 1) // PVI.
		| (UINT64_C(1) << 2) // TSD.
		| (UINT64_C(1) << 3) // DE.
		| (UINT64_C(1) << 4) // PSE.
		| CR4_PAE
		| CR4_MCE
		| (UINT64_C(1) << 7) // PGE.
		| (UINT64_C(1) << 8) // PCE.
		| (UINT64_C(1) << 9) // OSFXSR.
		| (UINT64_C(1) << 10) // OSXMMEXCPT.
		| (UINT64_C(1) << 11) // UMIP.
		| CR4_LA57
		| (UINT64_C(1) << 16) // FSGSBASE.
		| CR4_PCIDE
		| (UINT64_C(1) << 20) // SMEP.
		| (UINT64_C(1) << 21); // SMAP.

constexpr uint8_t DB_VECTOR = 1;
constexpr uint8_t UD_VECTOR = 6;
constexpr uint8_t GP_VECTOR = 13;
constexpr uint8_t AC_VECTOR = 17;
constexpr uint8_t MC_VECTOR = 18;

// Types of events that we inject or that cause exits.
// VMX and SVM use the same encoding for these types.
constexpr uint8_t kEventExternalInterrupt = 0;
constexpr uint8_t kEventNmi = 2;
constexpr uint8_t kEventHardwareException = 3;
constexpr uint8_t kEventSoftwareInterrupt = 4;

bool isCanonical(uint64_t address);

// XSETBV raises #GP for all other values.
bool isValidXcr0(uint64_t value);

} // namespace x86_virt

struct X86VirtualizedCpu : VirtualizedCpu {
	virtual void storeBasicRegs(const HelX86VirtualizationBasicRegs *regs) = 0;
	virtual void loadBasicRegs(HelX86VirtualizationBasicRegs *regs) = 0;

	virtual bool storeMsrs(const HelX86VirtualizationMsrs *msrs) = 0;
	virtual void loadMsrs(HelX86VirtualizationMsrs *msrs) = 0;

	bool assertInterrupt(uint64_t number, bool level) override;

protected:
	// An event to inject on the next entry, an event whose delivery was interrupted by
	// a VM exit or an exception that an emulated instruction raised.
	struct Event {
		uint8_t type;
		uint8_t vector;
		bool hasErrorCode;
		uint32_t errorCode;
		// For software interrupts and exceptions.
		uint32_t instructionLength;
	};

	void queueException(uint8_t vector, bool hasErrorCode, uint32_t errorCode);

	// Validates the completion that is passed to run() and applies it.
	// Returns an error if run() must fail. If skipInstruction is set, the completed
	// instruction needs to be skipped (by advancing RIP by pendingCompletion_.instructionLength).
	frg::optional<Error> applyCompletion(const HelVmexitCompletion *completion,
			uint64_t &rax, uint64_t &rbx, uint64_t &rcx, uint64_t &rdx, bool &skipInstruction);

	// Records an exit that userspace needs to complete and return its HelVmexitReason.
	HelVmexitReason requestMsrCompletion(bool write, uint64_t rax, uint64_t rcx, uint64_t rdx,
			uint32_t instructionLength);
	HelVmexitReason requestCpuidCompletion(uint64_t rax, uint64_t rcx, uint32_t instructionLength);
	HelVmexitReason requestHyperCallCompletion(uint32_t instructionLength);
	HelVmexitReason requestIoCompletion(uint16_t port, uint8_t size, bool in, bool string,
			uint64_t rax, uint32_t instructionLength);

	// Returns false if the access raises #GP.
	bool emulateLapicMsr(uint32_t index, bool write, uint64_t now,
			VirtualLapic::WriteEffects &effects, uint64_t &rax, uint64_t &rdx);

	// Blocks until an interrupt can be delivered, the deadline passes, a kick is
	// pending or the thread is cancelled. Spurious wakeups are possible.
	void waitForGuestInterrupt(frg::optional<uint64_t> deadline, bool interruptsEnabled);

	bool reinjectValid_ = false;
	Event reinject_{};

	VirtualLapic lapic_;

	// The guest executed HLT and waits for an interrupt.
	// TODO: The VMM can neither read nor reset this state (e.g., to reset a halted vCPU).
	bool halted_ = false;

	// The exit that userspace needs to complete (see HelVmexitCompletion).
	struct PendingCompletion {
		uint32_t exitReason;
		// Length of the instruction that the completion skips.
		uint32_t instructionLength;
		// For port I/O.
		uint8_t ioSize;
		bool ioIn;
		bool ioString;
	};
	bool completionPending_ = false;
	PendingCompletion pendingCompletion_{};
};

} // namespace thor
