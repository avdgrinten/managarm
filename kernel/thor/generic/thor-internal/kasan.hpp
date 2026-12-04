#pragma once
#include <thor-internal/arch-generic/cpu.hpp>
#include <thor-internal/physical.hpp>

namespace thor {

#ifdef THOR_KASAN
inline constexpr bool kasanEnabled = true;
#else
inline constexpr bool kasanEnabled = false;
#endif

// Each byte of KASAN shadow covers (1 << kasanShift) bytes of memory.
inline constexpr int kasanShift = 3;

// Address of the shadow of the given pointer. Only valid if KASAN is enabled.
uintptr_t kasanShadowAddress(const void *pointer);

// Maps shadow for the given range. The new shadow is poisoned. The address and the size of the
// range must be multiples of (kPageSize << kasanShift), i.e., of what a page of shadow covers.
// Takes one page from the magazine for each page of shadow.
void mapKasanShadow(void *pointer, size_t size, PageMagazine &magazine);

// Unmaps the shadow of the given range and returns its pages.
// The shadow needs to be shot down before the pages are freed.
PageChain unmapKasanShadow(void *pointer, size_t size);

// Reports a KASAN failure (and panics) if the address of a page fault is in the KASAN shadow.
// Faults on shadow happen if instrumented code accesses memory whose shadow is not mapped
// (e.g., kernel virtual memory that is not allocated).
void reportKasanShadowFault(uintptr_t address, void *ip);

void unpoisonKasanShadow(void *pointer, size_t size);
void poisonKasanShadow(void *pointer, size_t size);
void cleanKasanShadow(void *pointer, size_t size);

void validateKasanClean(void *pointer, size_t size);

void scrubStackFrom(uintptr_t top, Continuation cont);

} // namespace thor
