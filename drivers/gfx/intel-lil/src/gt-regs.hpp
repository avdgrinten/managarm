#pragma once

#include <stdint.h>

#include <arch/mem_space.hpp>
#include <arch/register.hpp>

// The registers that lil leaves to the driver: those of the interrupts, which can be accessed while
// the GT sleeps.
//
// Linux v7.3: drivers/gpu/drm/xe/regs/xe_irq_regs.h, unless a register says otherwise

namespace regs {

// The registers that enable interrupts have a half for each of two classes of units, and those that
// mask them one for each of two units.
inline constexpr arch::field<uint32_t, uint16_t> lowerUnit{0, 16};
inline constexpr arch::field<uint32_t, uint16_t> upperUnit{16, 16};

// The top level. It has to be disabled and enabled again around handling an interrupt.
//
// DG1_MSTR_TILE_INTR
inline constexpr arch::bit_register<uint32_t> topInterrupts{0x190008};
namespace top_interrupts {
inline constexpr arch::field<uint32_t, bool> enable{31, 1};
inline constexpr arch::field<uint32_t, bool> tile0{0, 1};
} // namespace top_interrupts

// Which part of the GPU raised the interrupt; writing the bits clears them.
//
// GFX_MSTR_IRQ
inline constexpr arch::bit_register<uint32_t> tileInterrupts{0x190010};
namespace tile_interrupts {
// One for each of the gtInterrupts.
inline constexpr arch::field<uint32_t, uint8_t> gt{0, 2};
} // namespace tile_interrupts

// Which units of the GT raised interrupts; writing the bits clears them.
//
// GT_INTR_DW()
inline constexpr uint32_t gtInterrupts = 0x190018;
// Selects a unit, by its bit in gtInterrupts, for interruptIdentity.
//
// IIR_REG_SELECTOR()
inline constexpr uint32_t interruptSelector = 0x190070;
// INTR_IDENTITY_REG()
inline constexpr uint32_t interruptIdentity = 0x190060;
namespace interrupt_identity {
inline constexpr arch::field<uint32_t, bool> valid{31, 1};
inline constexpr arch::field<uint32_t, uint8_t> instance{20, 6};
inline constexpr arch::field<uint32_t, uint8_t> unitClass{16, 3};
inline constexpr arch::field<uint32_t, uint16_t> events{0, 16};
} // namespace interrupt_identity

// GUC_SG_INTR_ENABLE and GUC_SG_INTR_MASK; the GuC of the main GT is the upper unit.
inline constexpr arch::bit_register<uint32_t> gucInterruptEnable{0x190038};
inline constexpr arch::bit_register<uint32_t> gucInterruptMask{0x1900E8};
// xe_guc_regs.h, GUC_INTR_GUC2HOST
inline constexpr uint16_t gucEventMessage = 1u << 15;

// RENDER_COPY_INTR_ENABLE; the render engine is the upper unit and all copy engines the lower one.
inline constexpr arch::bit_register<uint32_t> engineInterruptEnable{0x190030};
// RCS0_RSVD_INTR_MASK and BCS_RSVD_INTR_MASK; each engine is the upper unit.
inline constexpr arch::bit_register<uint32_t> renderInterruptMask{0x190090};
inline constexpr arch::bit_register<uint32_t> copyInterruptMask{0x1900A0};
// XEHPC_BCS7_BCS8_INTR_MASK
inline constexpr arch::bit_register<uint32_t> copy8InterruptMask{0x19011C};
// A command requested the interrupt. GT_MI_USER_INTERRUPT
inline constexpr uint16_t engineEventUser = 1u << 0;

// The enable and mask registers of all units of both GTs. xe_irq.c, gt_irq_reset()
inline constexpr uint32_t gtInterruptEnables[] = {
    0x190030, 0x190034, 0x190038, 0x19003C, 0x190040, 0x190044, 0x190048
};
inline constexpr uint32_t gtInterruptMasks[] = {
    0x190090,
    0x1900A0,
    0x1900A8,
    0x1900AC,
    0x1900D0,
    0x1900D4,
    0x1900E4,
    0x1900E8,
    0x1900EC,
    0x1900F0,
    0x1900F4,
    0x190100,
    0x190104,
    0x190110,
    0x190114,
    0x190118,
    0x19011C,
};

// Blocks of four registers for the interrupts of pcode and of the graphics unit.
//
// PCU_IRQ_OFFSET and GU_MISC_IRQ_OFFSET
inline constexpr uint32_t otherInterrupts[] = {0x444E0, 0x444F0};
// xe_irq.c, IMR(), IIR() and IER()
inline constexpr uint32_t otherInterruptMask = 0x4;
inline constexpr uint32_t otherInterruptStatus = 0x8;
inline constexpr uint32_t otherInterruptEnable = 0xC;

// Enables the interrupts of the display engine as a whole.
//
// i915/display/intel_display_regs.h, GEN11_DISPLAY_INT_CTL
inline constexpr arch::scalar_register<uint32_t> displayInterrupts{0x44200};

// Tells the GuC about messages.
//
// xe_guc_regs.h, GUC_HOST_INTERRUPT
inline constexpr arch::scalar_register<uint32_t> gucNotify{0x1901F0};

// Reading it has no effect of its own.
//
// xe_regs.h, VF_CAP_REG
inline constexpr arch::scalar_register<uint32_t> vfCapabilities{0x1901F8};

} // namespace regs
