#include <algorithm>

#include <async/algorithm.hpp>
#include <async/oneshot-event.hpp>
#include <async/scope.hpp>
#include <frg/std_compat.hpp>
#include <helix/clock.hpp>
#include <helix/ipc.hpp>
#include <helix/timer.hpp>

#include "core/drm/core.hpp"
#include "core/drm/syncobj.hpp"

bool drm_core::Syncobj::Entry::isSignaled() const {
	return std::ranges::all_of(fences, [] (const auto &fence) {
		return fence->isSignaled();
	});
}

void drm_core::Syncobj::reset() {
	_entries.clear();
	_prunedPoint = 0;
}

void drm_core::Syncobj::replaceFences(std::vector<std::shared_ptr<Fence>> fences) {
	_entries.clear();
	_prunedPoint = 0;
	_entries.push_back({0, std::move(fences)});
	_submitted.raise();
}

void drm_core::Syncobj::addPoint(uint64_t point, std::vector<std::shared_ptr<Fence>> fences) {
	// Like Linux' dma_fence_chain_init(), clamp points that do not increase.
	if(!_entries.empty())
		point = std::max(point, _entries.back().point);
	_entries.push_back({point, std::move(fences)});
	// Timelines that are only waited on by the GPU are never read; prune them here, too.
	_prune();
	_submitted.raise();
}

void drm_core::Syncobj::submit(uint64_t point, std::vector<std::shared_ptr<Fence>> fences) {
	if(point)
		addPoint(point, std::move(fences));
	else
		replaceFences(std::move(fences));
}

void drm_core::Syncobj::_prune() {
	while(_entries.size() > 1 && _entries.front().isSignaled()) {
		_prunedPoint = _entries.front().point;
		_entries.pop_front();
	}
}

std::optional<std::vector<std::shared_ptr<drm_core::Fence>>>
drm_core::Syncobj::findFences(uint64_t point) {
	_prune();
	if(_entries.empty())
		return std::nullopt;

	size_t n;
	if(!point) {
		n = _entries.size();
	}else if(point <= _prunedPoint) {
		n = 0;
	}else{
		auto it = std::ranges::find_if(_entries, [&] (const Entry &entry) {
			return entry.point >= point;
		});
		if(it == _entries.end())
			return std::nullopt;
		n = it - _entries.begin() + 1;
	}

	std::vector<std::shared_ptr<Fence>> fences;
	for(size_t i = 0; i < n; ++i) {
		for(auto &fence : _entries[i].fences) {
			if(!fence->isSignaled())
				fences.push_back(fence);
		}
	}
	return fences;
}

uint64_t drm_core::Syncobj::query(bool lastSubmitted) {
	_prune();
	if(_entries.empty())
		return 0;
	if(lastSubmitted)
		return _entries.back().point;

	auto it = std::ranges::find_if(_entries, [] (const Entry &entry) {
		return !entry.isSignaled();
	});
	if(it == _entries.end())
		return _entries.back().point;
	if(it == _entries.begin())
		return _prunedPoint;
	return std::prev(it)->point;
}

async::result<bool> drm_core::Syncobj::waitSubmitted(uint64_t point, async::cancellation_token ct) {
	while(!findFences(point)) {
		if(!co_await _submitted.async_wait(ct))
			co_return false;
	}
	co_return true;
}

namespace {

struct WaitState {
	size_t numRequired;
	size_t numCompleted = 0;
	std::optional<uint32_t> first;
	async::oneshot_event done;

	bool isDone() const {
		return numCompleted >= numRequired;
	}

	void complete(uint32_t index) {
		if(!first)
			first = index;
		if(++numCompleted == numRequired)
			done.raise();
	}
};

bool isComplete(drm_core::SyncobjWait &wait, bool waitAvailable) {
	auto fences = wait.syncobj->findFences(wait.point);
	return fences && (waitAvailable || fences->empty());
}

async::result<void> waitOne(WaitState &state, drm_core::SyncobjWait &wait, uint32_t index,
		bool waitAvailable, async::cancellation_token ct) {
	std::optional<std::vector<std::shared_ptr<drm_core::Fence>>> fences;
	while(!fences) {
		if(!co_await wait.syncobj->waitSubmitted(wait.point, ct))
			co_return;
		fences = wait.syncobj->findFences(wait.point);
	}

	if(!waitAvailable) {
		for(auto &fence : *fences) {
			if(!co_await fence->wait(ct))
				co_return;
		}
	}

	state.complete(index);
}

} // namespace

async::result<std::optional<uint32_t>> drm_core::waitSyncobjs(std::vector<SyncobjWait> waits,
		bool waitAll, bool waitAvailable, uint64_t deadline) {
	// Like on Linux, waiting for no syncobjs succeeds immediately.
	WaitState state{.numRequired = waitAll ? waits.size() : std::min<size_t>(waits.size(), 1)};

	// Most waits are polls (or waits for fences that already signaled); avoid spawning waiters.
	std::vector<uint32_t> pending;
	for(uint32_t i = 0; i < waits.size(); ++i) {
		if(isComplete(waits[i], waitAvailable))
			state.complete(i);
		else
			pending.push_back(i);
	}
	if(state.isDone())
		co_return state.first.value_or(0);

	if(deadline <= helix::getClock())
		co_return std::nullopt;

	co_await async::race_and_cancel(
		[&] (async::cancellation_token ct) {
			return async::dynamic_scope<async::result<void>>(frg::stl_allocator{},
					[&, ct] (auto &spawn) {
				for(auto i : pending)
					spawn(waitOne(state, waits[i], i, waitAvailable, ct));
			});
		},
		[&] (async::cancellation_token ct) {
			return async::transform(state.done.wait(ct), [] (bool) { });
		},
		[&] (async::cancellation_token ct) {
			return async::transform(helix::sleepUntil(deadline, ct), [] (bool) { });
		}
	);

	if(!state.isDone())
		co_return std::nullopt;
	co_return state.first.value_or(0);
}

namespace {

// Like on Linux, syncobj fds only serve to pass syncobjs to other Files.
constexpr auto syncobjFileOperations = protocols::fs::FileOperations{};

} // namespace

drm_core::SyncobjFile::SyncobjFile(std::shared_ptr<Device> device,
		std::shared_ptr<Syncobj> syncobj, helix_ng::Credentials creds)
: _device{std::move(device)}, _syncobj{std::move(syncobj)}, _creds{creds} {
	_device->registerSyncobjFile(this, _creds);
}

drm_core::SyncobjFile::~SyncobjFile() {
	_device->unregisterSyncobjFile(_creds);
}

async::result<std::expected<int, managarm::fs::Errors>> drm_core::createSyncobjFile(
		std::shared_ptr<Device> device, std::shared_ptr<Syncobj> syncobj,
		helix_ng::Credentials processCredentials) {
	auto [localLane, remoteLane] = helix::createStream(true);

	// Like PrimeFiles, SyncobjFiles are identified by the credentials of their lane.
	char credsData[16];
	HEL_CHECK(helGetCredentials(remoteLane.getHandle(), 0, credsData));
	auto file = smarter::make_shared<SyncobjFile>(device, std::move(syncobj),
			helix_ng::Credentials{{credsData}});

	async::detach(protocols::fs::servePassthrough(
			std::move(localLane), file, &syncobjFileOperations));

	// Like on Linux, syncobj fds are close-on-exec.
	co_return co_await device->serveFd(remoteLane, processCredentials, true);
}
