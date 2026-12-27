#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <string>

#include "gc/gekko/gekko_ops.hpp"
#include "gc/mem1_writes.hpp"

namespace ezy::gc::wii {

// The console's memory as its devices see it: physical addresses (bits 30 and 31 of a pointer are
// dropped), big-endian. What falls outside reads as zeros and is not written.
class Guest {
public:
    explicit Guest(std::span<std::uint8_t> ram) : ram_(ram) {}
    void set_writes(Mem1Writes writes) { writes_ = writes; }

    [[nodiscard]] std::span<const std::uint8_t> bytes(std::uint32_t at, std::uint32_t count) const {
        at &= 0x3FFFFFFF;
        return is_ram(at, count, ram_.size()) ? std::span<const std::uint8_t>(ram_).subspan(at, count) : std::span<const std::uint8_t>{};
    }
    void write(std::uint32_t at, std::span<const std::uint8_t> from) {
        at &= 0x3FFFFFFF;
        const auto count = static_cast<std::uint32_t>(from.size());
        if (!count || !is_ram(at, count, ram_.size())) return;
        writes_.note(at, count);
        std::ranges::copy(from, ram_.begin() + at);
    }
    void fill(std::uint32_t at, std::uint32_t count, std::uint8_t value) {
        at &= 0x3FFFFFFF;
        if (!count || !is_ram(at, count, ram_.size())) return;
        writes_.note(at, count);
        std::fill_n(ram_.begin() + at, count, value);
    }
    [[nodiscard]] std::uint8_t read8(std::uint32_t at) const { return static_cast<std::uint8_t>(read(at, 1)); }
    [[nodiscard]] std::uint16_t read16(std::uint32_t at) const { return static_cast<std::uint16_t>(read(at, 2)); }
    [[nodiscard]] std::uint32_t read32(std::uint32_t at) const { return static_cast<std::uint32_t>(read(at, 4)); }
    [[nodiscard]] std::uint64_t read64(std::uint32_t at) const { return read(at, 8); }
    void write8(std::uint32_t at, std::uint8_t value) { store(at, value, 1); }
    void write16(std::uint32_t at, std::uint16_t value) { store(at, value, 2); }
    void write32(std::uint32_t at, std::uint32_t value) { store(at, value, 4); }
    void write64(std::uint32_t at, std::uint64_t value) { store(at, value, 8); }
    // Up to `most` characters, or to the first zero.
    [[nodiscard]] std::string text(std::uint32_t at, std::uint32_t most) const {
        std::string out;
        for (std::uint32_t i = 0; i < most; ++i) {
            const auto c = static_cast<char>(read8(at + i));
            if (!c) break;
            out += c;
        }
        return out;
    }

private:
    [[nodiscard]] std::uint64_t read(std::uint32_t at, std::uint32_t count) const {
        std::uint64_t value = 0;
        for (const auto byte : bytes(at, count)) value = value << 8 | byte;
        return value;
    }
    void store(std::uint32_t at, std::uint64_t value, std::uint32_t count) {
        std::uint8_t data[8];
        for (std::uint32_t i = 0; i < count; ++i) data[i] = static_cast<std::uint8_t>(value >> 8 * (count - 1 - i));
        write(at, std::span(data, count));
    }

    std::span<std::uint8_t> ram_;
    Mem1Writes writes_;
};

}  // namespace ezy::gc::wii
