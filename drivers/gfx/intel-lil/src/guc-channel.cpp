#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <print>
#include <utility>

#include <async/cancellation.hpp>
#include <frg/mutex.hpp>
#include <helix/timer.hpp>

#include "guc-channel.hpp"

// The channel follows Linux's drivers/gpu/drm/xe/xe_guc_ct.c, and the format of the messages is in
// abi/guc_communication_ctb_abi.h and abi/guc_messages_abi.h next to it.

namespace {

constexpr uint64_t millisecond = 1'000'000;
constexpr uint64_t second = 1000 * millisecond;

// Linux: guc_ct_send_recv() and guc_ct_send_wait_for_retry()
constexpr uint64_t responseTimeout = 1 * second;
constexpr uint64_t reserveTimeout = 1 * second;
// Linux: xe_guc_submit.c, disable_scheduling_deregister()
constexpr uint64_t eventTimeout = 5 * second;
constexpr uint64_t reservePollInterval = 1 * millisecond;
constexpr uint64_t retryDelay = 5 * millisecond;
constexpr unsigned int maxTries = 50;

// The header of a message in a ring counts the dwords after it.
constexpr uint32_t maxMessageSize = 255;
constexpr uint32_t sizeMask = 0xFF;
constexpr unsigned int fenceShift = 16;
constexpr uint16_t fenceMask = 0x7FFF;
// Marks messages without a response, as in Linux.
constexpr uint16_t untrackedFence = 0x8000;

// The first dword of a message.
constexpr uint32_t fromGuc = 1u << 31;
constexpr unsigned int typeShift = 28;
constexpr uint32_t typeMask = 0b111;
constexpr uint32_t dataMask = 0xFFF'FFFF;
constexpr uint32_t actionMask = 0xFFFF;
constexpr uint32_t errorMask = 0xFFFF;
constexpr unsigned int hintShift = 16;
constexpr uint32_t hintMask = 0xFFF;

enum class MessageType : uint8_t {
	request = 0,
	event = 1,
	// A request that the GuC only responds to if it fails.
	fastRequest = 2,
	busy = 3,
	retry = 5,
	failure = 6,
	success = 7,
};

// Linux: abi/guc_actions_abi.h, enum xe_guc_action
enum class Event : uint16_t {
	flushLog = 0x8003,
	crashDumpPosted = 0x8004,
	exception = 0x8005,
};

// Set if the GuC no longer reads or writes a ring, which is no error of its own.
constexpr uint32_t statusDisabled = 1u << 3;

MessageType typeOf(uint32_t message) {
	return static_cast<MessageType>((message >> typeShift) & typeMask);
}

uint32_t load(uint32_t &shared) { return std::atomic_ref{shared}.load(std::memory_order_acquire); }

void store(uint32_t &shared, uint32_t value) {
	std::atomic_ref{shared}.store(value, std::memory_order_release);
}

} // namespace

GucChannel::GucChannel(
    std::span<std::byte> requests,
    std::span<std::byte> responses,
    size_t ringOffset,
    Operations operations
)
: requests_{makeRing(requests, ringOffset)},
  responses_{makeRing(responses, ringOffset)},
  operations_{std::move(operations)} {}

GucChannel::Ring GucChannel::makeRing(std::span<std::byte> buffer, size_t ringOffset) {
	assert(buffer.size() > ringOffset);
	auto ring = buffer.subspan(ringOffset);
	return {
	    .descriptor = reinterpret_cast<Descriptor *>(buffer.data()),
	    .dwords = {reinterpret_cast<uint32_t *>(ring.data()), ring.size() / sizeof(uint32_t)},
	};
}

async::result<std::expected<uint32_t, GucError>>
GucChannel::request(std::span<const uint32_t> message) {
	assert(!message.empty() && message.size() <= maxMessageSize);
	auto action = message[0] & actionMask;

	for (unsigned int tries = 1; tries <= maxTries; tries++) {
		PendingRequest pending;
		uint16_t fence;
		{
			co_await sendMutex_.async_lock();
			frg::unique_lock lock{frg::adopt_lock, sendMutex_};

			if (!co_await reserve(message.size() + 1, maxMessageSize + 1))
				co_return std::unexpected{GucError::broken};

			do {
				fence = nextFence_++ & fenceMask;
			} while (pending_.contains(fence));
			pending_.emplace(fence, &pending);
			write(fence, std::to_underlying(MessageType::request), message);
		}

		bool answered = co_await awaitResponse(pending);
		pending_.erase(fence);
		if (!answered && !broken_) {
			std::println("gfx/intel-lil: gt: the GuC does not answer request {:#x}", action);
			markBroken("the GuC does not answer");
		}
		if (broken_)
			co_return std::unexpected{GucError::broken};

		switch (typeOf(pending.response)) {
			case MessageType::success:
				co_return pending.response & dataMask;
			case MessageType::retry:
				co_await helix::sleepFor(tries * retryDelay);
				continue;
			default:
				std::println(
				    "gfx/intel-lil: gt: the GuC rejects request {:#x} with error {:#x}, hint {:#x}",
				    action,
				    pending.response & errorMask,
				    (pending.response >> hintShift) & hintMask
				);
				co_return std::unexpected{GucError::rejected};
		}
	}

	std::println("gfx/intel-lil: gt: the GuC keeps postponing request {:#x}", action);
	co_return std::unexpected{GucError::rejected};
}

async::result<bool> GucChannel::send(std::span<const uint32_t> message) {
	assert(!message.empty() && message.size() <= maxMessageSize);

	co_await sendMutex_.async_lock();
	frg::unique_lock lock{frg::adopt_lock, sendMutex_};

	if (!co_await reserve(message.size() + 1, 0))
		co_return false;
	writeUntracked(message);
	co_return true;
}

async::result<bool>
GucChannel::sendForEvent(std::span<const uint32_t> message, std::span<const uint32_t> event) {
	assert(!message.empty() && message.size() <= maxMessageSize);
	assert(!event.empty() && event.size() <= maxMessageSize);

	PendingEvent pending{.event = event};
	{
		co_await sendMutex_.async_lock();
		frg::unique_lock lock{frg::adopt_lock, sendMutex_};

		if (!co_await reserve(message.size() + 1, event.size() + 1))
			co_return false;
		pendingEvents_.push_back(&pending);
		writeUntracked(message);
	}

	bool reported = co_await awaitEvent(pending);
	pendingEvents_.remove(&pending);
	if (!reported && !broken_) {
		std::println(
		    "gfx/intel-lil: gt: the GuC does not finish {:#x} with event {:#x}",
		    message[0] & actionMask,
		    event[0]
		);
		markBroken("the GuC does not finish an action");
	}
	co_return !broken_;
}

async::result<bool> GucChannel::reserve(uint32_t size, uint32_t answerSize) {
	const uint32_t ringSize = requests_.dwords.size();
	// Half of the other ring is for what the driver asks for, the rest for other events.
	const size_t maxAnswers = responses_.dwords.size() / 2;
	auto pendingAnswers = [&] {
		size_t dwords = pending_.size() * (maxMessageSize + 1);
		for (auto pending : pendingEvents_)
			dwords += pending->event.size() + 1;
		return dwords;
	};

	uint64_t waited = 0;
	while (!broken_) {
		auto head = load(requests_.descriptor->head);
		if (head >= ringSize)
			break;
		// One dword stays free, as the ring is empty if both offsets are equal.
		auto space = (head + ringSize - requests_.offset - 1) % ringSize;

		bool answerFits = !answerSize || pendingAnswers() + answerSize <= maxAnswers;
		if (answerFits && space >= size) {
			if (requests_.offset + size <= ringSize)
				co_return true;
			// Messages do not wrap around; the GuC skips zeros.
			std::ranges::fill(requests_.dwords.subspan(requests_.offset), 0);
			requests_.offset = 0;
			store(requests_.descriptor->tail, 0);
			operations_.notify();
			continue;
		}

		if (waited >= reserveTimeout)
			break;
		co_await helix::sleepFor(reservePollInterval);
		waited += reservePollInterval;
	}

	markBroken("the GuC does not read its messages");
	co_return false;
}

void GucChannel::write(uint16_t fence, uint32_t type, std::span<const uint32_t> message) {
	auto out = requests_.dwords.subspan(requests_.offset);
	out[0] = uint32_t{fence} << fenceShift | static_cast<uint32_t>(message.size());
	// The origin of the driver is 0.
	std::ranges::copy(message, out.begin() + 1);
	out[1] |= type << typeShift;
	requests_.offset = (requests_.offset + message.size() + 1) % requests_.dwords.size();
	store(requests_.descriptor->tail, requests_.offset);
	operations_.notify();
}

void GucChannel::writeUntracked(std::span<const uint32_t> message) {
	auto number = nextFence_++ & fenceMask;
	sentActions_[number % sentActions_.size()] = message[0] & actionMask;
	write(number | untrackedFence, std::to_underlying(MessageType::fastRequest), message);
}

async::result<bool> GucChannel::awaitResponse(PendingRequest &pending) {
	while (true) {
		auto busyCount = pending.busyCount;
		{
			async::cancellation_event cancelWait;
			helix::TimeoutCancellation timer{responseTimeout, cancelWait};
			co_await pending.done.wait(cancelWait);
			co_await timer.retire();
		}
		if (pending.completed)
			co_return true;

		// The response may be there without an interrupt.
		receive();
		if (broken_)
			co_return false;
		if (pending.completed) {
			std::println("gfx/intel-lil: gt: the interrupt of the GuC was lost");
			co_return true;
		}
		if (pending.busyCount == busyCount)
			co_return false;
	}
}

async::result<bool> GucChannel::awaitEvent(PendingEvent &pending) {
	{
		async::cancellation_event cancelWait;
		helix::TimeoutCancellation timer{eventTimeout, cancelWait};
		co_await pending.done.wait(cancelWait);
		co_await timer.retire();
	}
	if (!pending.completed) {
		receive();
		if (pending.completed && !broken_)
			std::println("gfx/intel-lil: gt: the interrupt of the GuC was lost");
	}
	co_return pending.completed;
}

void GucChannel::receive() {
	const uint32_t ringSize = responses_.dwords.size();
	auto descriptor = responses_.descriptor;

	while (!broken_) {
		if (load(descriptor->status) & ~statusDisabled)
			return markBroken("the GuC reports an error in its messages");
		auto tail = load(descriptor->tail);
		if (tail >= ringSize)
			return markBroken("the GuC's messages end outside of their buffer");
		if (tail == responses_.offset)
			return;

		uint32_t available = (tail + ringSize - responses_.offset) % ringSize;
		auto header = responses_.dwords[responses_.offset];
		uint32_t size = header & sizeMask;
		if (!size || size + 1 > available)
			return markBroken("a message of the GuC has an invalid size");

		// Handling a message may call receive() again, so this one is done with the ring before.
		std::array<uint32_t, maxMessageSize> message;
		for (uint32_t i = 0; i < size; i++)
			message[i] = responses_.dwords[(responses_.offset + 1 + i) % ringSize];
		responses_.offset = (responses_.offset + 1 + size) % ringSize;
		store(descriptor->head, responses_.offset);

		handleMessage(header >> fenceShift, std::span{message}.first(size));
	}
}

void GucChannel::handleMessage(uint32_t fence, std::span<const uint32_t> message) {
	if (!(message[0] & fromGuc))
		return markBroken("a message of the GuC claims to be from the driver");

	switch (typeOf(message[0])) {
		case MessageType::event:
			return handleEvent(message);
		case MessageType::busy:
		case MessageType::retry:
		case MessageType::failure:
		case MessageType::success:
			break;
		default:
			return markBroken("a message of the GuC has an unknown type");
	}

	if (fence & untrackedFence) {
		std::println(
		    "gfx/intel-lil: gt: the GuC answers {:#x} with {:#x}",
		    sentActions_[(fence & fenceMask) % sentActions_.size()],
		    message[0]
		);
		return markBroken("the GuC rejects a message");
	}

	auto it = pending_.find(fence);
	if (it == pending_.end() || it->second->completed) {
		std::println("gfx/intel-lil: gt: unexpected response {:#x} of the GuC", message[0]);
		return;
	}
	auto pending = it->second;
	if (typeOf(message[0]) == MessageType::busy) {
		pending->busyCount++;
		return;
	}
	pending->response = message[0];
	pending->complete();
}

void GucChannel::handleEvent(std::span<const uint32_t> message) {
	auto action = message[0] & actionMask;
	switch (static_cast<Event>(action)) {
		case Event::flushLog:
			// The log is only read when the GuC fails.
			return;
		case Event::crashDumpPosted:
		case Event::exception:
			return markBroken("the GuC has crashed");
	}

	auto data = message.subspan(1);
	auto it = std::ranges::find_if(pendingEvents_, [&](auto pending) {
		return !pending->completed && pending->event[0] == action
		       && std::ranges::equal(pending->event.subspan(1), data);
	});
	if (it != pendingEvents_.end())
		return (*it)->complete();

	if (!operations_.onEvent(action, data))
		std::println(
		    "gfx/intel-lil: gt: unexpected event {:#x} of the GuC with {} dwords, {:#x} {:#x}",
		    action,
		    data.size(),
		    data.size() > 0 ? data[0] : 0,
		    data.size() > 1 ? data[1] : 0
		);
}

void GucChannel::markBroken(const char *reason) {
	if (std::exchange(broken_, true))
		return;
	std::println("gfx/intel-lil: gt: {}", reason);

	// Waking up a request may remove it from the map.
	while (true) {
		auto it =
		    std::ranges::find_if(pending_, [](auto &entry) { return !entry.second->completed; });
		if (it == pending_.end())
			break;
		it->second->complete();
	}
	while (true) {
		auto it =
		    std::ranges::find_if(pendingEvents_, [](auto pending) { return !pending->completed; });
		if (it == pendingEvents_.end())
			break;
		(*it)->complete();
	}

	operations_.onBroken();
}

void GucChannel::logState() {
	auto log = [](const char *name, const Ring &ring) {
		std::println(
		    "gfx/intel-lil: gt: GuC {}: head {:#x}, tail {:#x}, status {:#x}, the driver is at "
		    "{:#x}",
		    name,
		    load(ring.descriptor->head),
		    load(ring.descriptor->tail),
		    load(ring.descriptor->status),
		    ring.offset
		);
	};
	log("requests", requests_);
	log("responses", responses_);
	std::println(
	    "gfx/intel-lil: gt: {} requests and {} events are pending",
	    pending_.size(),
	    pendingEvents_.size()
	);
}
