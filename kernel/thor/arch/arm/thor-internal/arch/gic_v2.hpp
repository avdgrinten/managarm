#pragma once

#include <initgraph.hpp>
#include <thor-internal/arch-generic/cpu.hpp>
#include <thor-internal/arch/gic.hpp>
#include <thor-internal/irq.hpp>
#include <arch/mem_space.hpp>

namespace thor {

struct GicCpuInterfaceV2;

struct GicDistributorV2 {
	friend struct GicCpuInterfaceV2;

	GicDistributorV2(uintptr_t addr);

	void init();
	void initOnThisCpu();
	void sendIpi(uint8_t ifaceNo, uint8_t id);
	void sendIpiToTargets(uint8_t targetList, uint8_t id);
	void sendIpiToOthers(uint8_t id);
	void dumpPendingSgis();

	frg::string<KernelAlloc> buildPinName(uint32_t irq);

	struct Pin : Gic::Pin {
		friend struct GicDistributorV2;

		Pin(GicDistributorV2 *parent, uint32_t irq)
		: Gic::Pin{parent->buildPinName(irq)}, parent_{parent}, irq_{irq} {}

		std::expected<IrqStrategy, Error> program(TriggerMode mode, Polarity polarity) override;
		void mask() override;
		void unmask() override;
		void endOfInterrupt() override;

		void activate();
		void deactivate();

		bool setMode(TriggerMode trigger) override;

	private:
		void setAffinity_(uint8_t ifaceNo);
		void setPriority_(uint8_t prio);

		GicDistributorV2 *parent_;
		uint32_t irq_;
	};

	std::expected<smarter::shared_ptr<Pin>, Error> setupIrq(uint32_t irq, TriggerMode mode);
	smarter::shared_ptr<Pin> getPin(uint32_t irq);
	uint32_t irqCount() const;

private:
	uint8_t getCurrentCpuIfaceNo_();

	uintptr_t base_;
	arch::mem_space space_;
	frg::vector<smarter::shared_ptr<Pin>, KernelAlloc> irqPins_;
};

struct GicCpuInterfaceV2 {
	GicCpuInterfaceV2(GicDistributorV2 *dist, uintptr_t addr, size_t size);

	void init();

	// returns {cpuId, irqId}
	frg::tuple<uint8_t, uint32_t> get();
	void eoi(uint8_t cpuId, uint32_t irqId);

	uint8_t getCurrentPriority();

	GicDistributorV2 *getDistributor() const {
		return dist_;
	}

	uint8_t interfaceNumber() const {
		return ifaceNo_;
	}

private:
	GicDistributorV2 *dist_;
	arch::mem_space space_;
	bool useSplitEoiDeact_;

	uint8_t ifaceNo_;
};

struct GicV2 : public Gic {
	void sendIpi(int cpuId, uint8_t id);
	// Returns the number of CPUs that the SGI is sent to.
	size_t sendIpi(const frg::dyn_bitset<KernelAlloc> &targets, uint8_t id);
	size_t sendIpiToOthers(uint8_t id);

	// Sends an IPI to a CPU that did not set up its CPU interface yet.
	void sendIpiToInterface(uint8_t ifaceNo, uint8_t id);

	CpuIrq getIrq();
	void eoi(uint32_t cpuId, uint32_t id);

	std::expected<smarter::shared_ptr<Pin>, Error> setupIrq(uint32_t irq, TriggerMode trigger) override;
	smarter::shared_ptr<Pin> getPin(uint32_t irq) override;
	uint32_t irqCount() override;
};

bool initGicV2();
bool initGicV2FromAcpi(uintptr_t distributor, uintptr_t cpuInterface, size_t cpuInterfaceSize);
void initGicOnThisCpuV2();

}
