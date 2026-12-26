#pragma once

#include <stdint.h>
#include <vector>

// The commands of the engines that the driver itself uses.
//
// Linux v7.3: drivers/gpu/drm/xe/instructions/xe_mi_commands.h, unless a command says otherwise

namespace commands {

constexpr uint32_t mi(uint32_t opcode) { return opcode << 23; }

// Commands with a length store the number of their dwords less 2.
constexpr uint32_t mi(uint32_t opcode, uint32_t numDwords) { return mi(opcode) | (numDwords - 2); }

inline constexpr uint32_t noop = mi(0x00);
inline constexpr uint32_t userInterrupt = mi(0x02);
// Lets another context preempt this one here.
inline constexpr uint32_t arbCheck = mi(0x05);
// Whether other contexts can preempt this one.
inline constexpr uint32_t disablePreemption = mi(0x08);
inline constexpr uint32_t enablePreemption = mi(0x08) | 1u << 0;
inline constexpr uint32_t batchEnd = mi(0x0A);

// Stops the engine from parsing commands ahead of the one that it executes. Linux: xe_ring_ops.c,
// preparser_disable()
constexpr uint32_t disablePreparser(bool disable) { return arbCheck | 1u << 8 | (disable ? 1 : 0); }

// Loads registers with constants; followed by pairs of address and value.
constexpr uint32_t loadRegisters(uint32_t count) { return mi(0x22, 2 * count + 1); }
// The addresses are relative to the registers of the engine.
inline constexpr uint32_t loadEngineRegisters = 1u << 19;
// The images of contexts have this (MI_LRI_FORCE_POSTED); Linux does not say what it does.
inline constexpr uint32_t loadPosted = 1u << 12;

// Copies a register; followed by the source and the destination.
inline constexpr uint32_t copyRegister = mi(0x2A, 3);
inline constexpr uint32_t copyToEngineRegister = 1u << 19;
inline constexpr uint32_t copyFromEngineRegister = 1u << 18;

// Writes a register of the engine, whose address is relative to the engine, to the GTT; followed by
// the register and the address in two dwords.
inline constexpr uint32_t storeEngineRegisterGtt = mi(0x24, 4) | 1u << 22 | 1u << 19;

// Writes a dword to the GTT; followed by the address in two dwords and the value.
inline constexpr uint32_t storeDwordGtt = mi(0x20, 4) | 1u << 22;

// Writes a qword to the address space of the context; followed by the address and the value, in two
// dwords each.
inline constexpr uint32_t storeQword = mi(0x20, 5) | 1u << 21;

// Executes a batch; followed by the address in two dwords. The address is one in the GTT, unless
// the command has the flag.
inline constexpr uint32_t batchStart = mi(0x31, 3);
inline constexpr uint32_t batchInAddressSpace = 1u << 8;

// Calculates with the general purpose registers of the engine; followed by the operations. Linux:
// instructions/xe_alu_commands.h
constexpr uint32_t math(uint32_t numOperations) { return mi(0x1A, numOperations + 1); }

namespace alu {

enum class Operand : uint32_t {
	reg0 = 0x00,
	reg1 = 0x01,
	reg2 = 0x02,
	sourceA = 0x20,
	sourceB = 0x21,
	accumulator = 0x31,
};

constexpr uint32_t
operation(uint32_t opcode, Operand first = Operand::reg0, Operand second = Operand::reg0) {
	return opcode << 20 | static_cast<uint32_t>(first) << 10 | static_cast<uint32_t>(second);
}

constexpr uint32_t load(Operand to, Operand from) { return operation(0x080, to, from); }
constexpr uint32_t loadInverted(Operand to, Operand from) { return operation(0x480, to, from); }
constexpr uint32_t store(Operand to, Operand from) { return operation(0x180, to, from); }
// Both calculate accumulator from sourceA and sourceB.
inline constexpr uint32_t bitAnd = operation(0x102);
inline constexpr uint32_t bitOr = operation(0x103);

} // namespace alu

// Flushes what the copy engine has written; followed by an address in two dwords and a value, which
// are 0 unless a flag needs them.
namespace flush {

inline constexpr uint32_t command = mi(0x26, 4);
// Writes the value, as a dword, once the flush is done.
inline constexpr uint32_t writeDword = 1u << 14;
// Also flushes the metadata of compressed memory.
inline constexpr uint32_t metadata = 1u << 16;
inline constexpr uint32_t invalidateTlb = 1u << 18;
// A flag in the lower half of the address, which is one in the GTT then.
inline constexpr uint32_t gtt = 1u << 2;

} // namespace flush

// Lets the copy engine copy the metadata of compressed memory; followed by the source and the
// destination, in two dwords each. Linux: instructions/xe_gpu_commands.h, XY_CTRL_SURF_COPY_BLT
namespace copy_metadata {

inline constexpr uint32_t command = 0x2u << 29 | 0x48u << 22 | (5 - 2);
// The source is memory with the new metadata as its contents, instead of memory that has it.
inline constexpr uint32_t fromContents = 1u << 21;
// For how many pages of 4 KiB to copy the metadata.
inline constexpr uint32_t maxPages = 1024;
constexpr uint32_t pages(uint32_t count) { return (count - 1) << 9; }
// The MOCS entry for the accesses, in the upper half of both addresses.
constexpr uint32_t mocs(uint32_t index) { return index << 28; }

} // namespace copy_metadata

// Flushes and invalidates caches of the render engine, and writes a value once that is done;
// followed by the second group of flags, the address in two dwords and the value in two dwords.
// Linux: instructions/xe_gpu_commands.h, PIPE_CONTROL_* and PIPE_CONTROL0_*
namespace pipe_control {

inline constexpr uint32_t command = 0x3u << 29 | 0x3u << 27 | 0x2u << 24 | (6 - 2);

// Flags in the command itself.
inline constexpr uint32_t flushUntypedDataport = 1u << 11;
inline constexpr uint32_t invalidateL3ReadOnly = 1u << 10;
inline constexpr uint32_t flushHdcPipeline = 1u << 9;

// Flags of the second group.
inline constexpr uint32_t invalidateCommands = 1u << 29;
inline constexpr uint32_t flushTiles = 1u << 28;
// The address is one in the GTT.
inline constexpr uint32_t gtt = 1u << 24;
// The address is an offset in the status page of the context.
inline constexpr uint32_t statusPage = 1u << 21;
inline constexpr uint32_t stallCommands = 1u << 20;
inline constexpr uint32_t invalidateTlb = 1u << 18;
inline constexpr uint32_t writeQword = 1u << 14;
inline constexpr uint32_t flushRenderTargets = 1u << 12;
inline constexpr uint32_t invalidateInstructions = 1u << 11;
inline constexpr uint32_t invalidateTextures = 1u << 10;
inline constexpr uint32_t flush = 1u << 7;
inline constexpr uint32_t flushData = 1u << 5;
inline constexpr uint32_t invalidateVertices = 1u << 4;
inline constexpr uint32_t invalidateConstants = 1u << 3;
inline constexpr uint32_t invalidateState = 1u << 2;
inline constexpr uint32_t flushDepth = 1u << 0;

} // namespace pipe_control

} // namespace commands
