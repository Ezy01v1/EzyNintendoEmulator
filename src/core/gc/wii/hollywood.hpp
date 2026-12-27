#pragma once

#include <array>
#include <cstdint>
#include <functional>

#include "gc/mmio.hpp"

namespace ezy::gc {
class Pi;
}

namespace ezy::gc::wii {

// Hollywood's registers at 0x0D000000 (WiiBrew, "Hardware/IPC" and "Hollywood/Registers"; Dolphin's
// Core/HW/WII_IPC.cpp for what the interrupt does; read on 2026-12-26). The Broadway talks through them to
// the ARM processor that runs IOS, which here is wii::Ios:
//   0x00 PPCMSG   the address of a request
//   0x04 PPCCTRL  X1 (bit 0) a request waits; Y2 (1) it was taken; Y1 (2) an answer waits; X2 (3)
//                 relaunch; IY1 (4) and IY2 (5) let Y1 and Y2 interrupt. Writing 1 to Y1 or Y2 clears it.
//   0x08 ARMMSG   the address of the request taken or answered
//   0x30 PPCIRQFLAG, 0x34 PPCIRQMASK  bit 30 is this one's; it is the PI's cause 14
// The others are stored and read back.
class Hollywood final : public MmioHandler {
public:
    explicit Hollywood(Pi& pi) : pi_(pi) {}
    // Called with the address of a request, and when an answer has been read: more can come.
    void set_sinks(std::function<void(std::uint32_t)> request, std::function<void()> free) {
        request_ = std::move(request);
        free_ = std::move(free);
    }
    // Whether the Broadway has done with the last acknowledgement or answer.
    [[nodiscard]] bool ready() const { return !(ctrl_ & (kY1 | kY2)) && !(flags_ & kIpcIrq); }
    void acknowledge(std::uint32_t address);
    void answer(std::uint32_t address);

    std::uint16_t read16(std::uint32_t offset) override;
    std::uint32_t read32(std::uint32_t offset) override;
    void write16(std::uint32_t offset, std::uint16_t value) override;
    void write32(std::uint32_t offset, std::uint32_t value) override;

private:
    static constexpr std::uint32_t kX1 = 1, kY2 = 2, kY1 = 4, kX2 = 8, kIy1 = 16, kIy2 = 32, kIpcIrq = 1u << 30;
    void update();

    Pi& pi_;
    std::function<void(std::uint32_t)> request_;
    std::function<void()> free_;
    std::uint32_t ppc_message_ = 0, arm_message_ = 0, ctrl_ = 0, flags_ = 0, mask_ = 0;
    std::array<std::uint32_t, 0x100> stored_{};
};

}  // namespace ezy::gc::wii
