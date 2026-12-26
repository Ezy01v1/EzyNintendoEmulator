#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace ezy::gc::wii {

// AES-128 in CBC mode (FIPS 197), only to decrypt: what the partitions of a Wii disc use.
class Aes {
public:
    using Block = std::array<std::uint8_t, 16>;
    explicit Aes(const Block& key);
    // In place. `data` is whole blocks.
    void decrypt(Block iv, std::span<std::uint8_t> data) const;

private:
    std::array<std::array<std::uint32_t, 4>, 11> keys_{};  // in the order of use, for the tables
};

}  // namespace ezy::gc::wii
