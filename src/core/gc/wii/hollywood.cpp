#include "gc/wii/hollywood.hpp"

#include <string>

#include "gc/gekko/gekko.hpp"
#include "gc/pi.hpp"

namespace ezy::gc::wii {

void Hollywood::update() {
    if (((ctrl_ & kY1) && (ctrl_ & kIy1)) || ((ctrl_ & kY2) && (ctrl_ & kIy2))) flags_ |= kIpcIrq;
    pi_.set_cause(Pi::kIpc, (flags_ & mask_) != 0);
}

void Hollywood::acknowledge(std::uint32_t address) {
    ctrl_ &= ~kX1;
    arm_message_ = address;
    ctrl_ |= kY2;
    update();
}

void Hollywood::answer(std::uint32_t address) {
    arm_message_ = address;
    ctrl_ |= kY1;
    update();
}

std::uint32_t Hollywood::read32(std::uint32_t offset) {
    switch (offset) {
        case 0x00: return ppc_message_;
        case 0x04: return ctrl_;
        case 0x08: return arm_message_;
        case 0x30: return flags_;
        case 0x34: return mask_;
        case 0x214: return 0x11;  // the revision, as 0x80003138
        default: break;
    }
    if (offset >= stored_.size() * 4 || (offset & 3)) throw UnmodeledRegister("a read of Hollywood's register at " + std::to_string(offset), 0x0D000000 + offset);
    return stored_[offset / 4];
}

void Hollywood::write32(std::uint32_t offset, std::uint32_t value) {
    switch (offset) {
        case 0x00: ppc_message_ = value; return;
        case 0x04: {
            ctrl_ = (ctrl_ & ~(kIy1 | kIy2 | kX2 | (value & (kY1 | kY2)))) | (value & (kIy1 | kIy2 | kX2));
            // Clearing one with its interrupt on asks for the interrupt too: the SDK's handler
            // clears that flag right after.
            if (((value & kY1) && (ctrl_ & kIy1)) || ((value & kY2) && (ctrl_ & kIy2))) flags_ |= kIpcIrq;
            if (value & kX1) {
                ctrl_ |= kX1;
                if (request_) request_(ppc_message_);
            }
            update();
            if (free_) free_();
            return;
        }
        case 0x30:
            flags_ &= ~value;
            update();
            if (free_) free_();
            return;
        case 0x34:
            mask_ = value;
            update();
            return;
        default: break;
    }
    if (offset >= stored_.size() * 4 || (offset & 3)) throw UnmodeledRegister("a write to Hollywood's register at " + std::to_string(offset), 0x0D000000 + offset);
    stored_[offset / 4] = value;
}

std::uint16_t Hollywood::read16(std::uint32_t offset) {
    const auto value = read32(offset & ~3u);
    return static_cast<std::uint16_t>((offset & 2) ? value : value >> 16);
}

void Hollywood::write16(std::uint32_t offset, std::uint16_t) {
    throw UnmodeledRegister("a 16-bit write to Hollywood's register at " + std::to_string(offset), 0x0D000000 + offset);
}

}  // namespace ezy::gc::wii
