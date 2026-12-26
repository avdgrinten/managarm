#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstring>
#include <iterator>
#include <print>

#include "engine-context.hpp"
#include "gpu-commands.hpp"

// Linux v7.3: drivers/gpu/drm/xe/xe_lrc.c for the memory of a context, and xe_ring_ops.c for jobs.

namespace {

constexpr size_t pageSize = 0x1000;

// The parts of the memory: the ring, the image, the page of Progress and the one with the batch
// that the engine executes when it switches to the context.
constexpr size_t ringSize = 0x4000;
constexpr size_t imageOffset = ringSize;

// The largest job with its padding, in dwords.
constexpr size_t maxJobSize = 40;
// The ring also has the first commands of the context, and never gets full.
static_assert((EngineContext::maxPendingJobs + 1) * maxJobSize * sizeof(uint32_t) < ringSize);

// The image starts with the context's status page. The part from this offset on is free. Linux:
// xe_lrc.h, LRC_PPHWSP_FLUSH_INVAL_SCRATCH_ADDR
constexpr uint32_t statusScratchOffset = 0x34 * 4;

// Where the registers of the engines start. Linux: regs/xe_engine_regs.h
constexpr uint32_t renderBase = 0x2000;
constexpr uint32_t copyBase = 0x22000;
constexpr uint32_t steeringRegister = renderBase + 0xCC;
// Has the bit that turns off an optimization of the state cache for which Mesa needs more flushes.
// Linux: regs/xe_gt_regs.h, COMMON_SLICE_CHICKEN3
constexpr uint32_t sliceRegister = 0x7304;
constexpr uint32_t disableStateCachePerfFixBit = 1u << 13;
constexpr uint32_t steeringEnable = 1u << 30;
constexpr unsigned int steeringGroupShift = 23;
constexpr unsigned int steeringInstanceShift = 16;
// Counts while the engine executes the context, which saves it. Relative to the engine, like those
// that follow.
constexpr uint32_t runtimeRegister = 0x3A8;
constexpr uint32_t generalRegister(uint32_t n) { return 0x600 + 8 * n; }

// The MOCS entry for accesses that bypass the caches, see lil's src/panther_lake/gt-caching.hpp.
constexpr uint32_t mocsUncached = 3;

// The registers that a context starts with follow the status page, as commands that load them. The
// engine expects each at its place. Linux: xe_lrc.c, XE2_CTX_COMMON, xe2_rcs_offsets and
// xe2_bcs_offsets
struct RegisterBlock {
	// The place of the command, in dwords.
	size_t dword;
	bool posted;
	std::span<const uint16_t> registers;
};

constexpr uint16_t ringRegisters[] = {
    0x244, // CTXT_SR_CTL
    0x034, // RING_BUFFER_HEAD
    0x030, // RING_BUFFER_TAIL
    0x038, // RING_BUFFER_START
    0x03C, // RING_BUFFER_CONTROL
    0x168, // BB_ADDR_UDW
    0x140, // BB_ADDR
    0x110, // BB_STATE
    0x1C0, // BB_PER_CTX_PTR
    0x1C4, // RCS_INDIRECT_CTX
    0x1C8, // RCS_INDIRECT_CTX_OFFSET
    0x180, // CCID
    0x2B4, // SEMAPHORE_TOKEN
    0x120, // PRT_BB_STATE
    0x124, // PRT_BB_STATE_UDW
};
constexpr uint16_t addressSpaceRegisters[] = {
    0x3A8, // CTX_TIMESTAMP
    0x3AC, // CTX_TIMESTAMP_UDW
    0x108, // INDIRECT_RING_STATE
    0x284, // unused
    0x280, // CS_ACC_CTR_THOLD
    0x27C, // CS_CTX_SYS_PASID
    0x278, // CS_CTX_ASID
    0x274, // PTBP_UDW
    0x270, // PTBP_LDW
};
constexpr uint16_t schedulingRegisters[] = {
    0x5A8, // CONTEXT_SCHEDULING_ATTRIBUTES
    0x5AC, // PREEMPTION_STATUS
};
constexpr uint16_t powerRegisters[] = {
    0x0C8, // R_PWR_CLK_STATE
};
constexpr uint16_t copyRegisters[] = {
    0x200, // BCS_SWCTRL
    0x204, // BLIT_CCTL
};
constexpr RegisterBlock renderBlocks[] = {
    {0x01, true, ringRegisters},
    {0x21, true, addressSpaceRegisters},
    {0x36, true, schedulingRegisters},
    {0x41, false, powerRegisters},
};
constexpr RegisterBlock copyBlocks[] = {
    {0x01, true, ringRegisters},
    {0x21, true, addressSpaceRegisters},
    {0x41, true, copyRegisters},
};

struct EngineLayout {
	// Where the registers of the engine start.
	uint32_t base;
	std::span<const RegisterBlock> blocks;
	// The dword after the last block.
	size_t registersEnd;
};

constexpr EngineLayout renderLayout{renderBase, renderBlocks, 0x44};
// Also for BCS8, as the addresses in an image are relative to the engine.
constexpr EngineLayout copyLayout{copyBase, copyBlocks, 0x46};

const EngineLayout &layoutOf(LilEngine engine) {
	return engine == LIL_ENGINE_RENDER ? renderLayout : copyLayout;
}

// The dwords with the values of registers in these blocks. Linux: regs/xe_lrc_layout.h
constexpr size_t contextControl = 0x03;
constexpr size_t ringHead = 0x05;
constexpr size_t ringTail = 0x07;
constexpr size_t ringStart = 0x09;
constexpr size_t ringControl = 0x0B;
constexpr size_t switchBatch = 0x13;
constexpr size_t runtimeLow = 0x23;
constexpr size_t runtimeHigh = 0x25;
constexpr size_t addressSpaceId = 0x2F;
constexpr size_t pageTablesHigh = 0x31;
constexpr size_t pageTablesLow = 0x33;

// Bits of these registers.
constexpr uint32_t restoreInhibit = 1u << 0;
// Whether the engine stays with the context while that waits for a semaphore.
constexpr uint32_t semaphoreSwitchInhibit = 1u << 3;
constexpr uint32_t ringValid = 1u << 0;
constexpr uint32_t switchBatchValid = 1u << 0;

// Stands in the image for the lower half of a runtime that only the engine knows. Linux: xe_lrc.h,
// XE_LRC_CTX_TIMESTAMP_ACTIVE
constexpr uint32_t runtimeActive = 1;

// Bits of the descriptor.
constexpr uint64_t descriptorValid = 1u << 0;
constexpr uint64_t descriptorLegacy64Bit = 3u << 3;
// LRC_PRIVILEGE, which Linux says to mean this instead.
constexpr uint64_t descriptorAddressSpace = 1u << 8;

constexpr uint32_t enableMasked(uint32_t bits) { return bits << 16 | bits; }

constexpr uint32_t low(uint64_t value) { return static_cast<uint32_t>(value); }
constexpr uint32_t high(uint64_t value) { return static_cast<uint32_t>(value >> 32); }

} // namespace

// Linux: xe_gt.c, emit_wa_job()
std::vector<uint32_t> makeSetupBatch(std::span<const LilContextRegister> registers) {
	using namespace commands;
	using enum alu::Operand;

	std::vector<uint32_t> batch;
	auto emit = [&](auto... dwords) { (batch.push_back(dwords), ...); };

	bool usesMath = false;
	bool usesSteering = false;
	for (const auto &r : registers) {
		if (r.masked) {
			emit(loadRegisters(1), r.address, r.mask << 16 | r.value);
			continue;
		}

		usesMath = true;
		if (r.replicated) {
			usesSteering = true;
			emit(
			    loadRegisters(1),
			    steeringRegister,
			    steeringEnable | uint32_t{r.group} << steeringGroupShift
			        | uint32_t{r.instance} << steeringInstanceShift
			);
		}
		emit(copyRegister | copyToEngineRegister, r.address, generalRegister(0));
		emit(
		    loadRegisters(2) | loadEngineRegisters,
		    generalRegister(1),
		    r.mask,
		    generalRegister(2),
		    r.value
		);
		emit(
		    math(8),
		    alu::load(sourceA, reg0),
		    alu::loadInverted(sourceB, reg1),
		    alu::bitAnd,
		    alu::store(reg0, accumulator),
		    alu::load(sourceA, reg0),
		    alu::load(sourceB, reg2),
		    alu::bitOr,
		    alu::store(reg0, accumulator)
		);
		emit(copyRegister | copyFromEngineRegister, generalRegister(0), r.address);
	}

	// The default image is not supposed to have what the calculations leave behind.
	if (usesMath)
		emit(
		    loadRegisters(3) | loadEngineRegisters,
		    generalRegister(0),
		    0u,
		    generalRegister(1),
		    0u,
		    generalRegister(2),
		    0u
		);
	if (usesSteering)
		emit(loadRegisters(1), steeringRegister, 0u);

	emit(batchEnd);
	return batch;
}

// Linux: xe_migrate.c, emit_copy_ccs()
std::vector<uint32_t> makeMetadataClearBatch(uint64_t address, uint64_t size, uint64_t zeros) {
	using namespace commands;
	static_assert(maxMetadataClearPart == copy_metadata::maxPages * pageSize);

	std::vector<uint32_t> batch;
	for (uint64_t offset = 0; offset < size; offset += maxMetadataClearPart) {
		const auto part = std::min(size - offset, maxMetadataClearPart);
		const auto to = address + offset;
		const uint32_t command[metadataClearDwords] = {
		    copy_metadata::command | copy_metadata::fromContents
		        | copy_metadata::pages(part / pageSize),
		    low(zeros),
		    high(zeros) | copy_metadata::mocs(mocsUncached),
		    low(to),
		    high(to) | copy_metadata::mocs(mocsUncached),
		};
		batch.insert(batch.end(), std::begin(command), std::end(command));
	}
	batch.push_back(batchEnd);
	return batch;
}

const char *engineName(LilEngine engine) {
	switch (engine) {
		case LIL_ENGINE_RENDER:
			return "render";
		case LIL_ENGINE_COPY0:
			return "BCS0";
		case LIL_ENGINE_COPY8:
			return "BCS8";
		case LIL_NUM_ENGINES:
			break;
	}
	return "unknown";
}

bool checkDefaultImage(
    LilEngine engine,
    std::span<const std::byte> image,
    std::span<const LilContextRegister> registers
) {
	std::vector<uint32_t> state(image.size() / sizeof(uint32_t) - pageSize / sizeof(uint32_t));
	memcpy(state.data(), image.data() + pageSize, state.size() * sizeof(uint32_t));

	// The driver has only written the registers at the start.
	auto numSaved = std::ranges::count_if(
	    std::span{state}.subspan(layoutOf(engine).registersEnd + 1),
	    [](uint32_t dword) { return dword != 0; }
	);
	std::println(
	    "gfx/intel-lil: gt: the default context of the {} engine has {} dwords of state",
	    engineName(engine),
	    numSaved
	);
	// The driver starts all rings at 0, and there is always a job.
	if (!state[ringHead]) {
		std::println(
		    "gfx/intel-lil: gt: the {} engine does not save its state", engineName(engine)
		);
		return false;
	}

	// The engine saves registers as commands that load them.
	for (const auto &r : registers) {
		bool found = false;
		for (size_t i = 0; i + 1 < state.size(); i++)
			found |= state[i] == r.address && (state[i + 1] & r.mask) == r.value;
		if (!found)
			std::println(
			    "gfx/intel-lil: gt: the default context does not have {:#x} & {:#x} = {:#x}",
			    r.address,
			    r.mask,
			    r.value
			);
	}
	return true;
}

size_t EngineContext::memorySize(size_t imageSize) {
	return imageOffset + imageSize + 2 * pageSize;
}

// Linux: xe_lrc.c, xe_lrc_ctx_init(). There is no indirect context, as none of the workarounds in
// it applies.
EngineContext::EngineContext(
    LilEngine engine,
    std::span<std::byte> memory,
    uint32_t address,
    size_t imageSize,
    std::span<const std::byte> defaultImage,
    std::optional<ContextAddressSpace> addressSpace,
    bool disableStateCachePerfFix
)
: engine_{engine},
  memory_{memory},
  address_{address},
  imageSize_{imageSize},
  hasAddressSpace_{addressSpace.has_value()},
  invalidateBeforeJobs_{addressSpace && addressSpace->invalidateBeforeJobs} {
	assert(memory.size() >= memorySize(imageSize));
	assert(!(address % pageSize));
	// The copy engines have no state cache.
	assert(engine == LIL_ENGINE_RENDER || !disableStateCachePerfFix);

	if (defaultImage.empty()) {
		writeInitialRegisters();
	} else {
		assert(defaultImage.size() == imageSize);
		// The status page stays empty.
		std::ranges::copy(defaultImage.subspan(pageSize), memory.begin() + imageOffset + pageSize);
	}

	setRegister(ringStart, address);
	setRegister(ringHead, 0);
	setRegister(ringTail, 0);
	setRegister(ringControl, (ringSize - pageSize) | ringValid);
	setRegister(runtimeLow, 0);
	setRegister(runtimeHigh, 0);
	if (addressSpace) {
		setRegister(pageTablesHigh, addressSpace->root >> 32);
		setRegister(pageTablesLow, static_cast<uint32_t>(addressSpace->root));
		setRegister(addressSpaceId, addressSpace->id);
	}

	const uint32_t first[] = {commands::enablePreemption};
	writeRing(first);
	if (disableStateCachePerfFix) {
		const uint32_t disable[] = {
		    commands::loadRegisters(1), sliceRegister, enableMasked(disableStateCachePerfFixBit)
		};
		writeRing(disable);
	}
	writeSwitchBatch();
}

// Linux: xe_lrc.c, setup_utilization_wa()
void EngineContext::writeSwitchBatch() {
	using namespace commands;

	const uint32_t registers = address_ + imageOffset + pageSize;
	const uint32_t batch[] = {
	    storeDwordGtt,
	    registers + static_cast<uint32_t>(runtimeLow * sizeof(uint32_t)),
	    0,
	    runtimeActive,
	    storeDwordGtt,
	    registers + static_cast<uint32_t>(runtimeHigh * sizeof(uint32_t)),
	    0,
	    0,
	    batchEnd,
	};
	const size_t offset = imageOffset + imageSize_ + pageSize;
	std::ranges::copy(std::as_bytes(std::span{batch}), memory_.begin() + offset);
	setRegister(switchBatch, (address_ + static_cast<uint32_t>(offset)) | switchBatchValid);
}

// Linux: xe_lrc.c, set_offsets() and set_context_control()
void EngineContext::writeInitialRegisters() {
	using namespace commands;

	const auto &layout = layoutOf(engine_);
	for (const auto &block : layout.blocks) {
		setRegister(
		    block.dword,
		    loadRegisters(block.registers.size()) | loadEngineRegisters
		        | (block.posted ? loadPosted : 0)
		);
		for (size_t i = 0; i < block.registers.size(); i++)
			setRegister(block.dword + 1 + 2 * i, layout.base + block.registers[i]);
	}
	setRegister(layout.registersEnd, batchEnd | 1u << 0);

	setRegister(contextControl, enableMasked(semaphoreSwitchInhibit | restoreInhibit));
}

uint64_t EngineContext::descriptor() const {
	return descriptorValid | descriptorLegacy64Bit | (hasAddressSpace_ ? descriptorAddressSpace : 0)
	       | (uint64_t{address_} + imageOffset);
}

uint32_t EngineContext::emitJob(const Job &job) {
	using namespace commands;
	const uint32_t number = ++lastJob_;

	commands_.clear();
	emit(
	    storeEngineRegisterGtt,
	    runtimeRegister,
	    progressAddress(offsetof(Progress, runtimeAtStart)),
	    0u
	);
	if (engine_ != LIL_ENGINE_RENDER && invalidateBeforeJobs_) {
		emitCopyInvalidation(number);
	} else {
		if (engine_ == LIL_ENGINE_RENDER)
			emitRenderInvalidation();
		emit(storeDwordGtt, progressAddress(offsetof(Progress, started)), 0u, number);
	}
	emit(
	    batchStart | (hasAddressSpace_ ? batchInAddressSpace : 0), low(job.batch), high(job.batch)
	);

	// Nothing may come between the end of the job and the write that reports it.
	emit(disablePreemption);
	if (engine_ == LIL_ENGINE_RENDER)
		emitRenderCompletion(job, number);
	else
		emitCopyCompletion(job, number);
	emit(userInterrupt, enablePreemption, arbCheck);

	assert(commands_.size() <= maxJobSize);
	writeRing(commands_);
	// The engine only reads this once the GuC tells it about the job.
	setRegister(ringTail, tail_);
	return number;
}

void
EngineContext::emitPipeControl(uint32_t flags0, uint32_t flags1, uint32_t address, uint32_t value) {
	emit(commands::pipe_control::command | flags0, flags1, address, 0u, value, 0u);
}

// Linux: xe_ring_ops.c, __emit_job_gen12_render_compute()
void EngineContext::emitRenderInvalidation() {
	using namespace commands;
	emit(disablePreparser(true));
	emitPipeControl(
	    pipe_control::invalidateL3ReadOnly,
	    pipe_control::invalidateCommands | pipe_control::invalidateInstructions
	        | pipe_control::invalidateTextures | pipe_control::invalidateVertices
	        | pipe_control::invalidateConstants | pipe_control::invalidateState
	        | (invalidateBeforeJobs_ ? pipe_control::invalidateTlb : 0) | pipe_control::writeQword
	        | pipe_control::statusPage | pipe_control::stallCommands,
	    statusScratchOffset,
	    0
	);
	emit(disablePreparser(false));
}

void EngineContext::emitRenderCompletion(const Job &job, uint32_t number) {
	using namespace commands;
	emitPipeControl(
	    pipe_control::flushHdcPipeline | pipe_control::flushUntypedDataport,
	    pipe_control::flushTiles | pipe_control::flushRenderTargets | pipe_control::flushDepth
	        | pipe_control::flushData | pipe_control::flush | pipe_control::stallCommands,
	    0,
	    0
	);
	if (job.finalWrite) {
		assert(hasAddressSpace_);
		auto [address, value] = *job.finalWrite;
		emit(storeQword, low(address), high(address), low(value), high(value));
	}
	emitPipeControl(
	    0,
	    pipe_control::gtt | pipe_control::writeQword | pipe_control::flush
	        | pipe_control::stallCommands,
	    progressAddress(offsetof(Progress, completed)),
	    number
	);
}

// Linux: xe_ring_ops.c, __emit_job_gen12_simple()
void EngineContext::emitCopyInvalidation(uint32_t number) {
	using namespace commands;
	emit(disablePreparser(true));
	emit(
	    flush::command | flush::writeDword | flush::invalidateTlb,
	    progressAddress(offsetof(Progress, started)) | flush::gtt,
	    0u,
	    number
	);
	emit(disablePreparser(false));
}

// Linux: xe_ring_ops.c, __emit_job_gen12_simple(), but with the metadata of compressed memory, as
// in emit_migration_job_gen12()
void EngineContext::emitCopyCompletion(const Job &job, uint32_t number) {
	using namespace commands;
	if (job.finalWrite) {
		assert(hasAddressSpace_);
		auto [address, value] = *job.finalWrite;
		emit(flush::command, 0u, 0u, 0u);
		emit(storeQword, low(address), high(address), low(value), high(value));
	}
	emit(
	    flush::command | flush::writeDword | flush::metadata,
	    progressAddress(offsetof(Progress, completed)) | flush::gtt,
	    0u,
	    number
	);
}

bool EngineContext::hasStarted(uint32_t number) const {
	auto started = std::atomic_ref{progress()->started}.load(std::memory_order_acquire);
	return static_cast<int32_t>(started - number) >= 0;
}

bool EngineContext::isDone(uint32_t number) const {
	auto completed = std::atomic_ref{progress()->completed}.load(std::memory_order_acquire);
	return static_cast<int32_t>(completed - number) >= 0;
}

std::optional<uint64_t> EngineContext::savedRuntime() const {
	auto registers = reinterpret_cast<uint32_t *>(memory_.data() + imageOffset + pageSize);
	auto load = [&](size_t dword) { return std::atomic_ref{registers[dword]}.load(); };
	// The engine writes one half after the other, so the upper one may not belong to the mark.
	auto high = load(runtimeHigh);
	auto low = load(runtimeLow);
	if (low == runtimeActive)
		return std::nullopt;
	return uint64_t{high} << 32 | low;
}

uint32_t EngineContext::runtimeAtStart() const {
	return std::atomic_ref{progress()->runtimeAtStart}.load(std::memory_order_acquire);
}

std::span<const std::byte> EngineContext::image() const {
	return memory_.subspan(imageOffset, imageSize_);
}

void EngineContext::logState() const {
	auto registers = reinterpret_cast<uint32_t *>(memory_.data() + imageOffset + pageSize);
	auto load = [](uint32_t &dword) { return std::atomic_ref{dword}.load(); };
	std::println(
	    "gfx/intel-lil: gt: context {:#x}: job {} is the last one, {} has started, {} is done; the "
	    "saved ring is at {:#x} from {:#x} to {:#x}",
	    address_ + imageOffset,
	    lastJob_,
	    load(progress()->started),
	    load(progress()->completed),
	    load(registers[ringStart]),
	    load(registers[ringHead]),
	    load(registers[ringTail])
	);
}

void EngineContext::setRegister(size_t dword, uint32_t value) {
	auto registers = reinterpret_cast<uint32_t *>(memory_.data() + imageOffset + pageSize);
	std::atomic_ref{registers[dword]}.store(value, std::memory_order_release);
}

// Linux: xe_lrc.c, xe_lrc_write_ring()
void EngineContext::writeRing(std::span<const uint32_t> commands) {
	auto ring = reinterpret_cast<uint32_t *>(memory_.data());
	auto write = [&](uint32_t dword) {
		ring[tail_ / sizeof(uint32_t)] = dword;
		tail_ = (tail_ + sizeof(uint32_t)) % ringSize;
	};
	std::ranges::for_each(commands, write);
	if (commands.size() % 2)
		write(commands::noop);
}

EngineContext::Progress *EngineContext::progress() const {
	return reinterpret_cast<Progress *>(memory_.data() + imageOffset + imageSize_);
}

uint32_t EngineContext::progressAddress(size_t offset) const {
	return address_ + imageOffset + imageSize_ + offset;
}
