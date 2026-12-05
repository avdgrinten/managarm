#pragma once

#include <eir/interface.hpp>
#include <thor-internal/address-space.hpp>
#include <thor-internal/elf-notes.hpp>

namespace thor {

struct FbInfo {
	uint64_t address;
	uint64_t pitch;
	uint64_t width;
	uint64_t height;
	uint64_t bpp;
	uint64_t type;
};

extern ManagarmElfNote<EirFramebuffer> framebufferNote;

void initializeBootFb(uint64_t address, uint64_t pitch, uint64_t width,
		uint64_t height, uint64_t bpp, uint64_t type, void *early_window);
void transitionBootFb();

// Displays the panic screen on the boot framebuffer unless userspace reconfigured the device.
// This is called on panic and thus it must not take locks.
void showPanicScreen();

} // namespace thor
