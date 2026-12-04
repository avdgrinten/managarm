#pragma once

#include <stddef.h>
#include <string.h>
#include <atomic>
#include <expected>
#include <optional>

#include <async/oneshot-event.hpp>
#include <async/queue.hpp>
#include <frg/container_of.hpp>
#include <frg/array.hpp>
#include <frg/vector.hpp>
#include <thor-internal/coroutine.hpp>
#include <thor-internal/cpu-data.hpp>
#include <thor-internal/error.hpp>
#include <thor-internal/kernel-heap.hpp>
#include <thor-internal/thread.hpp>
#include <thor-internal/universe.hpp>

namespace thor {

struct StreamPacket {
	friend struct Stream;
	friend struct StreamNode;

	StreamPacket()
	: _incompleteCount{0} { }

	void setup(unsigned int count) {
		_incompleteCount.store(count, std::memory_order_relaxed);
	}

	async::oneshot_primitive completion;

private:
	std::atomic<unsigned int> _incompleteCount;
};

enum {
	kTagNull,
	kTagDismiss,
	kTagOffer,
	kTagAccept,
	kTagImbueCredentials,
	kTagExtractCredentials,
	kTagSendKernelBuffer,
	kTagSendFlow,
	kTagRecvKernelBuffer,
	kTagRecvFlow,
	kTagPushDescriptor,
	kTagPullDescriptor
};

inline int getStreamOrientation(int tag) {
	switch(tag) {
	case kTagAccept:
	case kTagExtractCredentials:
	case kTagRecvKernelBuffer:
	case kTagRecvFlow:
	case kTagPullDescriptor:
		return -1;
	case kTagOffer:
	case kTagImbueCredentials:
	case kTagSendKernelBuffer:
	case kTagSendFlow:
	case kTagPushDescriptor:
		return 1;
	}
	return 0;
}

inline bool usesFlowProtocol(int tag) {
	return tag == kTagSendFlow || tag == kTagRecvFlow;
}

struct FlowPacket {
	void *data = nullptr;
	size_t size = 0;
	bool terminate = false;
	bool fault = false;
};

struct StreamNode {
	friend struct Stream;

	StreamNode() = default;

	StreamNode(const StreamNode &) = delete;

	StreamNode &operator= (const StreamNode &) = delete;

	int tag() const {
		return _tag;
	}

	void setup(int tag, StreamPacket *packet) {
		_tag = tag;
		_packet = packet;
	}

	frg::default_list_hook<StreamNode> processQueueItem;

	void complete() {
		auto n = _packet->_incompleteCount.fetch_sub(1, std::memory_order_acq_rel);
		assert(n > 0);
		if(n == 1)
			_packet->completion.raise();
	}

	smarter::shared_ptr<Stream, LanePolicy> _transmitLane;

	int _tag;
	StreamPacket *_packet;

public:
	// ------------------------------------------------------------------------
	// Transmission inputs.
	// ------------------------------------------------------------------------

	frg::array<char, 16> _inCredentials;
	size_t _maxLength;
	frg::unique_memory<KernelAlloc> _inBuffer;
	AnyDescriptor _inDescriptor;

	StreamNode *peerNode = nullptr;

	async::oneshot_event issueFlow;
	async::queue<FlowPacket, KernelAlloc> flowQueue{*kernelAlloc};

	// List of StreamNodes that will be submitted to the ancillary lane on offer/accept.
	frg::intrusive_list<
		StreamNode,
		frg::locate_member<
			StreamNode,
			frg::default_list_hook<StreamNode>,
			&StreamNode::processQueueItem
		>
	> ancillaryChain;

	// ------------------------------------------------------------------------
	// Transmission outputs.
	// ------------------------------------------------------------------------

	// TODO: Initialize outputs to zero to avoid leaks to usermode.
public:
	Error error() {
		return _error;
	}

	frg::array<char, 16> credentials() {
		return _transmitCredentials;
	}

	size_t actualLength() {
		return _actualLength;
	}

	frg::unique_memory<KernelAlloc> transmitBuffer() {
		return std::move(_transmitBuffer);
	}

	const frg::array<char, 16> &transmitCredentials() {
		return _transmitCredentials;
	}

	smarter::shared_ptr<Stream, LanePolicy> lane() {
		return std::move(_lane);
	}

	AnyDescriptor descriptor() {
		return std::move(_descriptor);
	}

public:
	Error _error{};
	frg::array<char, 16> _transmitCredentials;
	size_t _actualLength = 0;
	frg::unique_memory<KernelAlloc> _transmitBuffer;
	smarter::shared_ptr<Stream, LanePolicy> _lane;
	AnyDescriptor _descriptor;
};

using StreamList = frg::intrusive_list<
	StreamNode,
	frg::locate_member<
		StreamNode,
		frg::default_list_hook<StreamNode>,
		&StreamNode::processQueueItem
	>
>;

struct Stream final : RcuProtected, TwoPeerObject {
private:
	struct CtorToken {};

public:
	friend std::expected<
		frg::tuple<smarter::shared_ptr<Stream, LanePolicy>, smarter::shared_ptr<Stream, LanePolicy>>,
		Error
	> createStream(bool withCredentials);

	struct Submitter {
		void enqueue(const smarter::shared_ptr<Stream, LanePolicy> &lane, StreamList &chain);

		void run();

	private:
		StreamList _pending;
	};

	Stream(CtorToken, bool withCredentials = false);
	~Stream();

	// Submits a chain of operations to the stream.
	static void transmit(const smarter::shared_ptr<Stream, LanePolicy> &lane, StreamList &chain) {
		Submitter submitter;
		submitter.enqueue(lane, chain);
		submitter.run();
	}

	void shutdownLane(int lane);

	std::expected<std::array<char, 16>, Error> credentials() {
		if(!_creds)
			return std::unexpected{Error::illegalObject};
		return _creds->credentials();
	}

private:
	// Breaks the lane after its peer counter reached zero.
	void onPeersZero(int lane) override;

	static void _cancelItem(StreamNode *item, Error error);

	frg::optional<Credentials> _creds;

	frg::ticket_spinlock _mutex;

	// protected by _mutex.
	frg::intrusive_list<
		StreamNode,
		frg::locate_member<
			StreamNode,
			frg::default_list_hook<StreamNode>,
			&StreamNode::processQueueItem
		>
	> _processQueue[2];

	// Protected by _mutex.
	// Further submissions cannot happen (lane went out-of-scope).
	// Submissions to the paired lane return end-of-lane errors.
	bool _laneBroken[2];
	// Submissions are disallowed and return lane-shutdown errors.
	// Submissions to the paired lane return end-of-lane errors.
	bool _laneShutDown[2];
};

std::expected<
	frg::tuple<smarter::shared_ptr<Stream, LanePolicy>, smarter::shared_ptr<Stream, LanePolicy>>,
	Error
> createStream(bool withCredentials = false);

//---------------------------------------------------------------------------------------
// In-kernel stream utilities.
// Those are only used internally; not by the hel API.
//---------------------------------------------------------------------------------------

inline coroutine<Error> dismiss(smarter::shared_ptr<Stream, LanePolicy> lane) {
	StreamPacket packet;
	StreamNode node;
	packet.setup(1);
	node.setup(kTagDismiss, &packet);

	StreamList list;
	list.push_back(&node);
	Stream::transmit(lane, list);

	co_await packet.completion.wait();
	co_return node.error();
}

inline coroutine<frg::tuple<Error, smarter::shared_ptr<Stream, LanePolicy>>> offer(smarter::shared_ptr<Stream, LanePolicy> lane) {
	StreamPacket packet;
	StreamNode node;
	packet.setup(1);
	node.setup(kTagOffer, &packet);

	StreamList list;
	list.push_back(&node);
	Stream::transmit(lane, list);

	co_await packet.completion.wait();
	co_return frg::make_tuple(node.error(), node.lane());
}

inline coroutine<frg::tuple<Error, smarter::shared_ptr<Stream, LanePolicy>>> accept(smarter::shared_ptr<Stream, LanePolicy> lane) {
	StreamPacket packet;
	StreamNode node;
	packet.setup(1);
	node.setup(kTagAccept, &packet);

	StreamList list;
	list.push_back(&node);
	Stream::transmit(lane, list);

	co_await packet.completion.wait();
	co_return frg::make_tuple(node.error(), node.lane());
}

inline coroutine<frg::tuple<Error, frg::array<char, 16>>> extractCredentials(smarter::shared_ptr<Stream, LanePolicy> lane) {
	StreamPacket packet;
	StreamNode node;
	packet.setup(1);
	node.setup(kTagExtractCredentials, &packet);

	StreamList list;
	list.push_back(&node);
	Stream::transmit(lane, list);

	co_await packet.completion.wait();
	co_return frg::make_tuple(node.error(), node.credentials());
}

inline coroutine<Error> sendBuffer(smarter::shared_ptr<Stream, LanePolicy> lane, frg::unique_memory<KernelAlloc> buffer) {
	StreamPacket packet;
	StreamNode node;
	packet.setup(1);
	node.setup(kTagSendKernelBuffer, &packet);
	node._inBuffer = std::move(buffer);

	StreamList list;
	list.push_back(&node);
	Stream::transmit(lane, list);

	co_await packet.completion.wait();
	co_return node.error();
}

// Upper bound on the bragi heads of all protocols that thor serves.
inline constexpr size_t maxBragiHeadSize = 128;

// Fails with Error::bufferTooSmall if the peer sends more than maxLength bytes.
inline coroutine<frg::tuple<Error, frg::unique_memory<KernelAlloc>>> recvBuffer(smarter::shared_ptr<Stream, LanePolicy> lane,
		size_t maxLength) {
	StreamPacket packet;
	StreamNode node;
	packet.setup(1);
	node.setup(kTagRecvKernelBuffer, &packet);
	node._maxLength = maxLength;

	StreamList list;
	list.push_back(&node);
	Stream::transmit(lane, list);

	co_await packet.completion.wait();
	co_return frg::make_tuple(node.error(), node.transmitBuffer());
}

inline coroutine<Error> pushDescriptor(smarter::shared_ptr<Stream, LanePolicy> lane, AnyDescriptor descriptor) {
	StreamPacket packet;
	StreamNode node;
	packet.setup(1);
	node.setup(kTagPushDescriptor, &packet);
	node._inDescriptor = std::move(descriptor);

	StreamList list;
	list.push_back(&node);
	Stream::transmit(lane, list);

	co_await packet.completion.wait();
	co_return node.error();
}

inline coroutine<frg::tuple<Error, AnyDescriptor>> pullDescriptor(smarter::shared_ptr<Stream, LanePolicy> lane) {
	StreamPacket packet;
	StreamNode node;
	packet.setup(1);
	node.setup(kTagPullDescriptor, &packet);

	StreamList list;
	list.push_back(&node);
	Stream::transmit(lane, list);

	co_await packet.completion.wait();
	co_return frg::make_tuple(node.error(), node.descriptor());
}

//---------------------------------------------------------------------------------------

// Returns true if an IPC error is caused by the remote side not following the protocol.
inline bool isRemoteIpcError(Error e) {
	switch(e) {
		case Error::bufferTooSmall:
		case Error::transmissionMismatch:
			return true;
		default:
			return false;
	}
}


} // namespace thor
