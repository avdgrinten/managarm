#pragma once

#include <span>
#include <stddef.h>
#include <stdint.h>
#include <vector>

#include <lil/intel.h>

// Builds the batch that a context without a default image executes first, to set the registers that
// all other contexts are supposed to inherit.
std::vector<uint32_t> makeSetupBatch(std::span<const LilContextRegister> registers);

// Checks whether the render engine has saved its state in the image, and logs which of the
// registers do not have their values there.
bool
checkDefaultImage(std::span<const std::byte> image, std::span<const LilContextRegister> registers);

// What the render engine needs of a batch: it reads that many bytes beyond its end. Linux:
// xe_bb.c, bb_prefetch()
inline constexpr size_t batchPrefetchSize = 1024;

// The memory of a context of the render engine: its ring of jobs, the image in which the engine
// saves its state, and the progress of the jobs. This does not involve the GuC.
class RenderContext {
public:
	// How many jobs the ring has room for.
	static constexpr size_t maxPendingJobs = 64;

	// How much memory a context with an image of that size takes.
	static size_t memorySize(size_t imageSize);

	// The memory is zeroed, coherent and mapped at address in the GTT. The context starts with the
	// state in defaultImage, or with an undefined one if that is empty.
	RenderContext(
	    std::span<std::byte> memory,
	    uint32_t address,
	    size_t imageSize,
	    std::span<const std::byte> defaultImage
	);

	// How the GuC and the engine refer to the context.
	uint64_t descriptor() const;

	// Appends a job that executes the batch at that address in the GTT, and returns its number. No
	// more than maxPendingJobs may be pending afterwards.
	uint32_t emitJob(uint32_t batch);

	// Whether the job is done.
	bool isDone(uint32_t job) const;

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
	};

	void writeInitialRegisters();
	void setRegister(size_t dword, uint32_t value);
	// Writes to the ring, padded to a qword, but does not tell the engine.
	void writeRing(std::span<const uint32_t> commands);
	Progress *progress() const;
	uint32_t progressAddress(size_t offset) const;

	std::span<std::byte> memory_;
	uint32_t address_;
	size_t imageSize_;
	// Where the next command goes, in bytes from the start of the ring.
	uint32_t tail_ = 0;
	uint32_t lastJob_ = 0;
	std::vector<uint32_t> job_;
};
