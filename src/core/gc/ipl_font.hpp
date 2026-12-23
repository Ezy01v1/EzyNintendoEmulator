#pragma once

#include <cstdint>
#include <span>

namespace ezy::gc {

// The font for western languages in the IPL chip, which games read with the SDK's OSInitFont
// for their system messages. The console's own cannot be offered: this one has plain letters of
// 5 x 7 dots, for the characters 0x20-0x7E, in the same format (an OSFontHeader, the widths and
// a sheet of 2 bits a pixel, wrapped as Yay0).
inline constexpr std::uint32_t kIplFontBase = 0x1FCF00, kIplFontSize = 0x3000;
[[nodiscard]] std::span<const std::uint8_t> ipl_font();

}  // namespace ezy::gc
