#pragma once

#include <optional>
#include <span>
#include <stddef.h>
#include <stdint.h>
#include <vector>

#include <lil/intel.h>

// The size of the command that clears metadata, and for how much memory it does so at most.
inline constexpr size_t metadataClearDwords = 5;
inline constexpr uint64_t maxMetadataClearPart = 0x40'0000;

// Builds the batch that a context without a default image executes first, to set the registers that
// all other contexts are supposed to inherit.
std::vector<uint32_t> makeSetupBatch(std::span<const LilContextRegister> registers);

// Builds the batch with which the copy engine clears the metadata of compressed memory, so that the
// memory is not compressed anymore. There have to be null pages at zeros.
std::vector<uint32_t> makeMetadataClearBatch(uint64_t address, uint64_t size, uint64_t zeros);
// For how much memory a batch of that size can do so.
constexpr uint64_t maxMetadataClearSize(size_t batchSize) {
	return (batchSize / sizeof(uint32_t) - 1) / metadataClearDwords * maxMetadataClearPart;
}

const char *engineName(LilEngine engine);

// Checks whether the engine has saved its state in the image, and logs which of the registers do
// not have their values there.
bool checkDefaultImage(
    LilEngine engine,
    std::span<const std::byte> image,
    std::span<const LilContextRegister> registers
);

// How many bytes the copy engines may read beyond the end of a batch. The render engine may read
// up to 4 KiB, but the driver's batches for it are in the GTT, where that does no harm. Linux:
// xe_bb.c, bb_prefetch(), and Mesa: src/intel/dev/intel_device_info.c
inline constexpr size_t batchPrefetchSize = 1024;

// The address space in which a context executes its batches.
struct ContextAddressSpace {
	// What the root of its page tables would be as an entry of another table.
	uint64_t root;
	// Tells the address space apart from others in the TLB.
	uint32_t id;
	// Whether each job has to invalidate the TLB first.
	bool invalidateBeforeJobs = false;
};

struct Job {
	struct Write {
		uint64_t address;
		uint64_t value;
	};

	// The address of the batch, in the address space of the context or, if that has none, in the
	// GTT.
	uint64_t batch;
	// A qword that the job writes to the address space of the context once the batch is done.
	std::optional<Write> finalWrite{};
};

// The memory of a context of an engine: its ring of jobs, the image in which the engine
// saves its state, and the progress of the jobs. This does not involve the GuC.
class EngineContext {
public:
	// How many jobs the ring has room for.
	static constexpr size_t maxPendingJobs = 64;

	// How much memory a context with an image of that size takes.
	static size_t memorySize(size_t imageSize);

	// The memory is zeroed, coherent and mapped at address in the GTT. The context starts with the
	// state in defaultImage, or with an undefined one if that is empty. Without an address space, it
	// can only access the GTT.
	EngineContext(
	    LilEngine engine,
	    std::span<std::byte> memory,
	    uint32_t address,
	    size_t imageSize,
	    std::span<const std::byte> defaultImage,
	    std::optional<ContextAddressSpace> addressSpace,
	    bool disableStateCachePerfFix = false
	);

	LilEngine engine() const { return engine_; }

	// How the GuC and the engine refer to the context.
	uint64_t descriptor() const;

	// Appends the job and returns its number. No more than maxPendingJobs may be pending afterwards.
	uint32_t emitJob(const Job &job);

	bool hasStarted(uint32_t number) const;
	bool isDone(uint32_t number) const;

	// For how long the engine has executed the context, in ticks of its clock. Without a value
	// while it does so, as only the engine itself knows then.
	std::optional<uint64_t> savedRuntime() const;
	// The lower half of the runtime when the last job started.
	uint32_t runtimeAtStart() const;

	// What the engine has saved when it last switched to another context.
	std::span<const std::byte> image() const;

	void logState() const;

private:
	// Written by the jobs. Each takes a qword.
	struct Progress {
		uint32_t completed;
		uint32_t reserved0;
		uint32_t started;
		uint32_t reserved1;
		uint32_t runtimeAtStart;
		uint32_t reserved2;
	};

	void writeInitialRegisters();
	// Writes the batch that the engine executes whenever it has switched to the context.
	void writeSwitchBatch();
	void setRegister(size_t dword, uint32_t value);

	// These append to commands_.
	void emit(auto... dwords) { (commands_.push_back(dwords), ...); }
	void emitPipeControl(uint32_t flags0, uint32_t flags1, uint32_t address, uint32_t value);
	// Makes the batch of a job see what the CPU has written.
	void emitRenderInvalidation();
	// Makes the batch see changes of the address space, and reports that the job has started.
	void emitCopyInvalidation(uint32_t number);
	// Makes what the batch has written visible, and reports that the job is done.
	void emitRenderCompletion(const Job &job, uint32_t number);
	void emitCopyCompletion(const Job &job, uint32_t number);

	// Writes to the ring, padded to a qword, but does not tell the engine.
	void writeRing(std::span<const uint32_t> commands);
	Progress *progress() const;
	uint32_t progressAddress(size_t offset) const;

	LilEngine engine_;
	std::span<std::byte> memory_;
	uint32_t address_;
	size_t imageSize_;
	bool hasAddressSpace_;
	bool invalidateBeforeJobs_;
	// Where the next command goes, in bytes from the start of the ring.
	uint32_t tail_ = 0;
	uint32_t lastJob_ = 0;
	std::vector<uint32_t> commands_;
};
