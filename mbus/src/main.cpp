
#include <assert.h>
#include <format>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/auxv.h>
#include <algorithm>
#include <iostream>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <queue>
#include <variant>
#include <vector>

#include <frg/rbtree.hpp>

#include <async/oneshot-event.hpp>
#include <async/sequenced-event.hpp>
#include <async/result.hpp>
#include <async/queue.hpp>
#include <helix/ipc.hpp>
#include <protocols/mbus/client.hpp>

#include <bragi/helpers-all.hpp>
#include <bragi/helpers-std.hpp>
#include <core/dispatch.hpp>

#include "mbus.bragi.hpp"

// --------------------------------------------------------
// Entity
// --------------------------------------------------------

struct Entity {
	explicit Entity(int64_t id, uint64_t seq, std::string name,
			std::unordered_map<std::string, mbus_ng::AnyItem> properties)
	: _id{id}, _seq{seq}, _name{name}, _properties{std::move(properties)} { }

	int64_t id() const {
		return _id;
	}

	uint64_t seq() const {
		return _seq;
	}

	void updateSeq(uint64_t val) {
		assert(val > _seq);
		_seq = val;
	}

	const std::string &name() const & {
		return _name;
	}

	const std::unordered_map<std::string, mbus_ng::AnyItem> &getProperties() const {
		return _properties;
	}

	void updateProperty(std::string key, mbus_ng::AnyItem value) {
		_properties.emplace(key, value);
	}

	async::result<void> submitRemoteLane(helix::UniqueLane &&lane) {
		SubmittedLane pending{std::move(lane), {}};
		_submittedLanes.put(&pending);
		co_await pending.complete.wait();
	}

	async::result<helix::UniqueDescriptor> bind();

	frg::rbtree_hook seqNode;
private:
	int64_t _id;
	uint64_t _seq;
	std::string _name;
	std::unordered_map<std::string, mbus_ng::AnyItem> _properties;

	struct SubmittedLane {
		helix::UniqueLane lane;
		async::oneshot_primitive complete;
	};

	async::queue<SubmittedLane *, frg::stl_allocator> _submittedLanes;
};

struct EntitySeqLess {
	bool operator()(const Entity &a, const Entity &b) {
		return a.seq() < b.seq();
	}
};

async::result<helix::UniqueDescriptor> Entity::bind() {
	auto pending = *(co_await _submittedLanes.async_get());
	auto lane = std::move(pending->lane);
	pending->complete.raise(); // This destroys *pending

	co_return lane;
}

struct EqualsFilter;
struct Conjunction;
struct Disjunction;

using AnyFilter = std::variant<
	EqualsFilter,
	Conjunction,
	Disjunction
>;

struct EqualsFilter {
	explicit EqualsFilter(std::string property, std::string value)
	: _property(std::move(property)), _value{mbus_ng::StringItem{std::move(value)}} { }

	std::string getProperty() const { return _property; }
	mbus_ng::AnyItem getValue() const { return _value; }

private:
	std::string _property;
	mbus_ng::AnyItem _value;
};

struct Conjunction {
	explicit Conjunction(std::vector<AnyFilter> operands);

	const std::vector<AnyFilter> &getOperands() const;

private:
	std::vector<AnyFilter> operands_;
};

struct Disjunction {
	explicit Disjunction(std::vector<AnyFilter> operands);

	const std::vector<AnyFilter> &getOperands() const;

private:
	std::vector<AnyFilter> operands_;
};

Conjunction::Conjunction(std::vector<AnyFilter> operands)
	: operands_{std::move(operands)} {

}

const std::vector<AnyFilter> &Conjunction::getOperands() const {
	return operands_;
}

Disjunction::Disjunction(std::vector<AnyFilter> operands)
	: operands_{std::move(operands)} {

}

const std::vector<AnyFilter> &Disjunction::getOperands() const {
	return operands_;
}

static bool matchesFilter(const Entity *entity, const AnyFilter &filter) {
	if(auto real = std::get_if<EqualsFilter>(&filter); real) {
		auto &properties = entity->getProperties();
		auto it = properties.find(real->getProperty());
		if(it == properties.end())
			return false;
		if(std::holds_alternative<mbus_ng::StringItem>(real->getValue()) &&
				std::holds_alternative<mbus_ng::StringItem>(it->second)) {
			return std::get<mbus_ng::StringItem>(it->second).value == std::get<mbus_ng::StringItem>(real->getValue()).value;
		} else {
			std::cout << std::format("mbus: unhandled types in item matching: {} vs {}\n",
				real->getValue().index(), it->second.index());
			return false;
		}
	}else if(auto real = std::get_if<Conjunction>(&filter); real) {
		auto &operands = real->getOperands();
		return std::all_of(operands.begin(), operands.end(), [&] (const AnyFilter &operand) {
			return matchesFilter(entity, operand);
		});
	}else if(auto real = std::get_if<Disjunction>(&filter); real) {
		auto &operands = real->getOperands();
		return std::any_of(operands.begin(), operands.end(), [&] (const AnyFilter &operand) {
			return matchesFilter(entity, operand);
		});
	}else{
		throw std::runtime_error("Unexpected filter");
	}

	return false;
}


std::unordered_map<int64_t, std::shared_ptr<Entity>> allEntities;
int64_t nextEntityId = 1;

// Store the entities in an RB tree ordered by their sequence numbers to speed up lookup.
// TODO(qookie): Once we add a way to change properties (which requires a sequence number update),
//               we'll need to protect this tree with an async::mutex if we ever want to make mbus
//               multithreaded (to prevent concurrent update & traversal).
async::sequenced_event globalSeq;
using EntitySeqTree = frg::rbtree<
	Entity,
	&Entity::seqNode,
	EntitySeqLess
>;
EntitySeqTree entitySeqTree;

std::shared_ptr<Entity> getEntityById(int64_t id) {
	auto it = allEntities.find(id);
	if(it == allEntities.end())
		return nullptr;
	return it->second;
}

static AnyFilter decodeFilter(managarm::mbus::AnyFilter &protoFilter) {
	switch(protoFilter.type()) {
		case managarm::mbus::FilterType::EQUALS: {
			return EqualsFilter{protoFilter.path(), protoFilter.value()};
		}
		case managarm::mbus::FilterType::CONJUNCTION: {
			std::vector<AnyFilter> operands;
			for(auto &op : protoFilter.operands()) {
				operands.push_back(decodeFilter(op));
			}
			return Conjunction{operands};
		}
		case managarm::mbus::FilterType::DISJUNCTION: {
			std::vector<AnyFilter> operands;
			for(auto &op : protoFilter.operands()) {
				operands.push_back(decodeFilter(op));
			}
			return Disjunction{operands};
		}
		default: {
			throw std::runtime_error("Unexpected filter type");
		}
	}
}

auto seqLowerBound(uint64_t inSeq) {
	Entity *cur = entitySeqTree.get_root();
	Entity *successor = nullptr;

	while (cur) {
		if (cur->seq() > inSeq) {
			successor = cur;
			cur = EntitySeqTree::get_left(cur);
		} else if (cur->seq() < inSeq) {
			cur = EntitySeqTree::get_right(cur);
		} else {
			return cur;
		}
	}

	return successor;
}

async::result<std::tuple<uint64_t, uint64_t>>
tryEnumerate(managarm::mbus::EnumerateResponse &resp, uint64_t inSeq, const AnyFilter &filter) {
	auto actualSeq = co_await globalSeq.async_wait(inSeq);
	auto outSeq = actualSeq;

	// Find the first entity with an interesting seq number.
	auto cur = seqLowerBound(inSeq);

	constexpr size_t maxEntitiesPerMessage = 16;

	// At this point, cur and all successors should have ->seq() >= inSeq
	for (; cur; cur = EntitySeqTree::successor(cur)) {
		assert(cur->seq() >= inSeq);
		// The client doesn't want to see this.
		if (!matchesFilter(cur, filter)) continue;

		managarm::mbus::Entity protoEntity;
		protoEntity.set_id(cur->id());
		protoEntity.set_name(cur->name());
		for(auto kv : cur->getProperties()) {
			managarm::mbus::Property prop;
			prop.set_name(kv.first);
			prop.set_item(mbus_ng::encodeItem(kv.second));
			protoEntity.add_properties(prop);
		}

		resp.add_entities(protoEntity);

		// Limit the amount of entities we send at once.
		// Send back the seq number of the successor of the last entity
		// to the client, so it can pick back up where we left off.
		// This is correct since in the non-paginated case, the returned
		// seq number is the seq of the first new entity.
		if (resp.entities().size() >= maxEntitiesPerMessage) {
			outSeq = cur->seq() + 1;
			break;
		}
	}

	co_return {outSeq, actualSeq};
}

async::detached doEnumerate(helix::UniqueLane conversation, uint64_t inSeq, AnyFilter filter) {
	managarm::mbus::EnumerateResponse resp;
	resp.set_error(managarm::mbus::Error::SUCCESS);

	uint64_t curSeq = inSeq;

	while(true) {
		auto [outSeq, actualSeq] = co_await tryEnumerate(resp, curSeq, filter);

		if(!resp.entities().empty()) {
			// At least one entity was added into our response
			resp.set_out_seq(outSeq);
			resp.set_actual_seq(actualSeq);
			break;
		} else {
			// Something changed, but nothing of interest was inserted
			assert(outSeq == actualSeq);
			curSeq = actualSeq;
		}
	}

	auto [sendResp, sendTail] =
		co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::sendBragiHeadTail(resp, frg::stl_allocator{})
		);
	if(!checkClientIpc(sendResp.error()))
		co_return;
	if(!checkClientIpc(sendTail.error()))
		co_return;
}

async::detached doGetRemoteLane(helix::UniqueLane conversation, std::shared_ptr<Entity> entity) {
	auto remoteLane = co_await entity->bind();

	managarm::mbus::GetRemoteLaneResponse resp;
	resp.set_error(managarm::mbus::Error::SUCCESS);

	auto [sendResp, pushLane] =
		co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{}),
			helix_ng::pushDescriptor(remoteLane, kHelRightInvoke | kHelRightManage)
		);
	if(!checkClientIpc(sendResp.error()))
		co_return;
	if(!checkClientIpc(pushLane.error()))
		co_return;
}

struct HandleMgmtRequest {
	async::result<std::expected<void, DispatchError>> operator() (managarm::mbus::ServeRemoteLaneRequest &&, helix::BorrowedDescriptor conversation, bragi::preamble, std::shared_ptr<Entity> entity) {
		auto [pullLane] =
			co_await helix_ng::exchangeMsgs(
				conversation,
				helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage)
			);
		FRG_CO_TRY(checkClientIpc(pullLane.error()));

		co_await entity->submitRemoteLane(pullLane.descriptor());

		managarm::mbus::ServeRemoteLaneResponse resp;
		resp.set_error(managarm::mbus::Error::SUCCESS);

		auto [sendResp] =
			co_await helix_ng::exchangeMsgs(
				conversation,
				helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
			);
		FRG_CO_TRY(checkClientIpc(sendResp.error()));
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (managarm::mbus::UpdatePropertiesRequest &&req, helix::BorrowedDescriptor conversation, bragi::preamble preamble, std::shared_ptr<Entity> entity) {
		auto tailRes = co_await dispatchTail(req, conversation, preamble);
		if (!tailRes)
			co_return std::unexpected(tailRes.error());

		for(auto p : req.properties()) {
			entity->updateProperty(p.name(), mbus_ng::decodeItem(p.item()));
		}

		entitySeqTree.remove(entity.get());
		auto seq = globalSeq.next_sequence() - 1;
		entity->updateSeq(seq);
		entitySeqTree.insert(entity.get());
		globalSeq.raise();

		managarm::mbus::UpdatePropertiesResponse resp;
		resp.set_error(managarm::mbus::Error::SUCCESS);

		auto [sendResp] =
			co_await helix_ng::exchangeMsgs(
				conversation,
				helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
			);
		FRG_CO_TRY(checkClientIpc(sendResp.error()));
		co_return {};
	}
};

async::detached serveMgmtLane(helix::UniqueLane lane, std::shared_ptr<Entity> entity) {
	// TODO(qookie): Destroy the entity once the lane is closed.
	while(true) {
		auto res = co_await dispatchRequest<
			managarm::mbus::ServeRemoteLaneRequest,
			managarm::mbus::UpdatePropertiesRequest
		>(lane, HandleMgmtRequest{}, entity);
		if(!res) {
			if(res.error() == DispatchError::shutdown)
				co_return;
			if(res.error() == DispatchError::conversationClosed)
				continue;
			std::cout << "mbus: dispatch error on management lane" << std::endl;
		}
	}
}

struct HandleRequest {
	async::result<std::expected<void, DispatchError>> operator() (managarm::mbus::GetPropertiesRequest &&req, helix::BorrowedDescriptor conversation, bragi::preamble) {
		managarm::mbus::GetPropertiesResponse resp;
		auto entity = getEntityById(req.id());

		if(!entity) {
			resp.set_error(managarm::mbus::Error::NO_SUCH_ENTITY);
		} else {
			resp.set_error(managarm::mbus::Error::SUCCESS);
			for(auto kv : entity->getProperties()) {
				managarm::mbus::Property prop;
				prop.set_name(kv.first);
				prop.set_item(mbus_ng::encodeItem(kv.second));
				resp.add_properties(prop);
			}
		}

		auto [sendHead, sendTail] =
			co_await helix_ng::exchangeMsgs(
				conversation,
				helix_ng::sendBragiHeadTail(resp, frg::stl_allocator{})
			);
		FRG_CO_TRY(checkClientIpc(sendHead.error()));
		FRG_CO_TRY(checkClientIpc(sendTail.error()));
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (managarm::mbus::GetRemoteLaneRequest &&req, helix::BorrowedDescriptor conversation, bragi::preamble) {
		auto entity = getEntityById(req.id());
		if(!entity) {
			managarm::mbus::GetRemoteLaneResponse resp;
			resp.set_error(managarm::mbus::Error::NO_SUCH_ENTITY);

			auto [sendResp] =
				co_await helix_ng::exchangeMsgs(
					conversation,
					helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
				);
			FRG_CO_TRY(checkClientIpc(sendResp.error()));
			co_return {};
		}

		doGetRemoteLane(helix::UniqueLane{conversation.dup()}, std::move(entity));
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (managarm::mbus::EnumerateRequest &&req, helix::BorrowedDescriptor conversation, bragi::preamble preamble) {
		auto tailRes = co_await dispatchTail(req, conversation, preamble);
		if (!tailRes)
			co_return std::unexpected(tailRes.error());

		doEnumerate(helix::UniqueLane{conversation.dup()}, req.seq(),
				decodeFilter(req.filter()));
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (managarm::mbus::CreateObjectRequest &&req, helix::BorrowedDescriptor conversation, bragi::preamble preamble) {
		auto tailRes = co_await dispatchTail(req, conversation, preamble);
		if (!tailRes)
			co_return std::unexpected(tailRes.error());

		std::unordered_map<std::string, mbus_ng::AnyItem> properties;
		for(auto &kv : req.properties()) {
			properties.insert({kv.name(), mbus_ng::decodeItem(kv.item())});
		}

		// TODO(qookie): Introduce async::sequenced_event::current_sequence?
		//               We want the current seq because the input seq from the
		//               user is the seq of the first item to be returned
		//               (e.g. see doEnumerate pagination logic).
		auto seq = globalSeq.next_sequence() - 1;
		auto child = std::make_shared<Entity>(nextEntityId++, seq,
				std::move(req.name()), std::move(properties));

		allEntities.insert({ child->id(), child });
		entitySeqTree.insert(child.get());

		// Wake up all pending enumeration operations.
		globalSeq.raise();

		// Set up the management lane
		auto [localLane, remoteLane] = helix::createStream();
		serveMgmtLane(std::move(localLane), child);

		managarm::mbus::CreateObjectResponse resp;
		resp.set_error(managarm::mbus::Error::SUCCESS);
		resp.set_id(child->id());

		auto [sendResp, pushLane] =
			co_await helix_ng::exchangeMsgs(
				conversation,
				helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{}),
				helix_ng::pushDescriptor(remoteLane, kHelRightInvoke | kHelRightManage)
			);
		FRG_CO_TRY(checkClientIpc(sendResp.error()));
		FRG_CO_TRY(checkClientIpc(pushLane.error()));
		co_return {};
	}
};

async::detached serve(helix::UniqueLane lane) {
	while(true) {
		auto res = co_await dispatchRequest<
			managarm::mbus::GetPropertiesRequest,
			managarm::mbus::GetRemoteLaneRequest,
			managarm::mbus::EnumerateRequest,
			managarm::mbus::CreateObjectRequest
		>(lane, HandleRequest{});
		if(!res) {
			if(res.error() == DispatchError::shutdown)
				co_return;
			if(res.error() == DispatchError::conversationClosed)
				continue;
			std::cout << "mbus: dispatch error" << std::endl;
		}
	}
}

// --------------------------------------------------------
// main() function
// --------------------------------------------------------

int main() {
	std::cout << "Entering mbus" << std::endl;

	unsigned long xpipe;
	if(peekauxval(AT_XPIPE, &xpipe))
		throw std::runtime_error("No AT_XPIPE specified");

	// Create this thread's run queue before starting coroutines on it.
	helix::Dispatcher::global();
	serve(helix::UniqueLane(xpipe));
	async::run_forever(helix::currentDispatcher);
}

