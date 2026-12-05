#pragma once

#include <frg/dyn_bitset.hpp>
#include <thor-internal/arch/ints.hpp>
#include <thor-internal/kernel-heap.hpp>

namespace thor {

struct CpuData;

void sendPingIpi(CpuData *dstData);
void sendShootdownIpi();
// Targets only the given CPUs. The target set may include the current CPU.
void sendShootdownIpi(const frg::dyn_bitset<KernelAlloc> &targets);
void sendSelfCallIpi();
// Makes the given CPU call haltOnPanic(). This is best effort: unless the architecture has an
// NMI, CPUs that run with IRQs disabled are not interrupted.
// The caller must have disabled IRQs. Since this is called while panicking, it must
// neither take locks nor report errors by panicking.
void sendPanicIpi(CpuData *dstData);

} // namespace thor
