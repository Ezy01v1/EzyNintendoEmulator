#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ezy::gc::gx {

enum class TextureFormat : std::uint8_t { I4, I8, IA4, IA8, RGB565, RGB5A3, RGBA8, C4 = 8, C8, C14X2, CMPR = 14 };
enum class TlutFormat : std::uint8_t { IA8, RGB565, RGB5A3 };

std::size_t texture_size(TextureFormat format, int width, int height);
std::size_t palette_size(TextureFormat format);
// GX tiles in guest byte order, TLUT entries in host byte order, RGBA8 output (R in bits 0–7).
std::vector<std::uint32_t> decode_texture(TextureFormat format, int width, int height,
                                          std::span<const std::uint8_t> data,
                                          std::span<const std::uint16_t> tlut = {},
                                          TlutFormat tlut_format = TlutFormat::IA8);

}  // namespace ezy::gc::gx
