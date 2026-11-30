#include <thor-internal/executor-context.hpp>
#include <thor-internal/memory-controller.hpp>
#include <thor-internal/rcu.hpp>

namespace thor {

ExecutorContext *ExecutorContext::create(MemoryController *account) {
	AccountAllocator alloc{account};
	auto ctx = frg::construct<ExecutorContext>(alloc);
	// Assembly reaches the AssemblyExecutorContext fields through ExecutorContext pointers.
	assert(static_cast<void *>(static_cast<AssemblyExecutorContext *>(ctx)) == static_cast<void *>(ctx));
	if(account)
		ctx->memoryFloor = account->floor();
	return ctx;
}

void ExecutorContext::retire(ExecutorContext *ctx) {
	submitRcu(ctx, [] (RcuCallable *base) {
		auto derived = static_cast<ExecutorContext *>(base);
		frg::destruct(*kernelAlloc, derived);
	});
}

} // namespace thor
