#pragma once
#include <thor-internal/arch-generic/cpu.hpp>

namespace thor {

// Each byte of KASAN shadow covers (1 << kasanShift) bytes of memory.
inline constexpr int kasanShift = 3;

void unpoisonKasanShadow(void *pointer, size_t size);
void poisonKasanShadow(void *pointer, size_t size);
void cleanKasanShadow(void *pointer, size_t size);

void validateKasanClean(void *pointer, size_t size);

void scrubStackFrom(uintptr_t top, Continuation cont);

} // namespace thor
