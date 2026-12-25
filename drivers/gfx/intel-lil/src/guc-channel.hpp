#pragma once

#include <expected>
#include <functional>
#include <map>
#include <span>
#include <stdint.h>

#include <async/mutex.hpp>
#include <async/oneshot-event.hpp>
#include <async/result.hpp>

enum class GucError {
	// The GuC does not accept the request.
	rejected,
	// The channel does not work anymore.
	broken,
};

// Exchanges messages with the GuC through a pair of ring buffers.
struct GucChannel {
	struct Operations {
		// Tells the GuC about new messages.
		std::function<void()> notify;
		// Called once, when the channel breaks.
		std::function<void()> onBroken;
	};

	// Each buffer has a descriptor at its start and a ring from ringOffset on.
	GucChannel(
	    std::span<std::byte> requests,
	    std::span<std::byte> responses,
	    size_t ringOffset,
	    Operations operations
	);

	// Sends a request, whose first dword is the action, and returns the data of the response.
	async::result<std::expected<uint32_t, GucError>> request(std::span<const uint32_t> message);

	// Handles all messages of the GuC. To be called when it raises its interrupt.
	void receive();

	// Fails all requests from now on.
	void markBroken(const char *reason);

	void logState();

private:
	// Shared with the GuC. Offsets count dwords.
	struct Descriptor {
		uint32_t head;
		uint32_t tail;
		uint32_t status;
		uint32_t reserved[13];
	};

	struct Ring {
		Descriptor *descriptor;
		std::span<uint32_t> dwords;
		// The end that the driver moves: the tail for requests and the head for responses.
		uint32_t offset = 0;
	};

	struct PendingRequest {
		void complete() {
			completed = true;
			done.raise();
		}

		async::oneshot_event done;
		bool completed = false;
		// The first dword of the response.
		uint32_t response = 0;
		// How often the GuC has asked for patience.
		unsigned int busyCount = 0;
	};

	static Ring makeRing(std::span<std::byte> buffer, size_t ringOffset);

	// Waits until a message with that many dwords fits; false if the GuC does not make room.
	async::result<bool> reserve(uint32_t size);
	// Waits for the response; false if there is none.
	async::result<bool> awaitResponse(PendingRequest &pending);

	void handleMessage(uint32_t fence, std::span<const uint32_t> message);

	Ring requests_;
	Ring responses_;
	Operations operations_;

	// Held while a request is written.
	async::mutex sendMutex_;
	// The requests without a response, by the number that the GuC repeats in the response.
	std::map<uint16_t, PendingRequest *> pending_;
	uint16_t nextFence_ = 0;
	bool broken_ = false;
};
