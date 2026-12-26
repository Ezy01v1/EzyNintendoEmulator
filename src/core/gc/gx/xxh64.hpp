#pragma once

#include <cstdint>
#include <span>

namespace ezy::gc::gx {

// The XXH64 hash with seed 0 (its public specification), which names the textures of the packs
// made for Dolphin.
[[nodiscard]] std::uint64_t xxh64(std::span<const std::uint8_t> bytes);

}  // namespace ezy::gc::gx
