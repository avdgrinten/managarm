#include <thor-internal/pfn-db.hpp>

namespace thor {

void PfnDb::prepare(uint64_t pa, size_t size) {
	assert(!(pa & (kPageSize - 1)));
	assert(!(size & (kPageSize - 1)));

	Tree::magazine nodes;
	for(uint64_t pfn = pa >> kPageShift; pfn < (pa + size) >> kPageShift; ++pfn) {
		{
			IplGuard<ipl::noSchedule> guard;

			if(tree_.has_leaf(pfn))
				continue;
		}

		while(true) {
			{
				auto lock = frg::guard(&mutex_);

				if(tree_.ensure_leaf(nodes, pfn))
					break;
			}
			nodes.refill();
		}
	}
}

static frg::eternal<PfnDb> pfnDbSingleton;

PfnDb &globalPfnDb() {
	return pfnDbSingleton.get();
}

} // namespace thor
