#include "gc/gx/texture_decode.hpp"

#include <array>
#include <numeric>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

#include "gc/gx/gx_state.hpp"

namespace ezy::gc::gx {
namespace {

// GX tile geometry and channel packing documented by Dolphin's TextureDecoder_Generic.cpp.
struct Tile { int width, height, bytes; };

Tile tile_for(TextureFormat format) {
    switch (format) {
        case TextureFormat::I4:
        case TextureFormat::C4:
        case TextureFormat::CMPR: return {8, 8, 32};
        case TextureFormat::I8:
        case TextureFormat::IA4:
        case TextureFormat::C8: return {8, 4, 32};
        case TextureFormat::IA8:
        case TextureFormat::RGB565:
        case TextureFormat::RGB5A3:
        case TextureFormat::C14X2: return {4, 4, 32};
        case TextureFormat::RGBA8: return {4, 4, 64};
    }
    throw GxError("unknown GX texture format " + std::to_string(static_cast<unsigned>(format)), 0x88);
}

unsigned be16(const std::uint8_t* bytes) { return unsigned{bytes[0]} << 8 | bytes[1]; }
unsigned expand4(unsigned v) { return v * 17; }
unsigned expand5(unsigned v) { return v << 3 | v >> 2; }
unsigned expand6(unsigned v) { return v << 2 | v >> 4; }
unsigned expand3(unsigned v) { return v << 5 | v << 2 | v >> 1; }
std::uint32_t rgba(unsigned r, unsigned g, unsigned b, unsigned a = 255) { return r | g << 8 | b << 16 | a << 24; }
std::uint32_t intensity(unsigned i, unsigned a) { return rgba(i, i, i, a); }

std::uint32_t rgb565(unsigned v) { return rgba(expand5(v >> 11), expand6(v >> 5 & 63), expand5(v & 31)); }
std::uint32_t rgb5a3(unsigned v) {
    if (v & 0x8000) return rgba(expand5(v >> 10 & 31), expand5(v >> 5 & 31), expand5(v & 31));
    return rgba(expand4(v >> 8 & 15), expand4(v >> 4 & 15), expand4(v & 15), expand3(v >> 12));
}

std::uint32_t paletted(std::span<const std::uint16_t> palette, unsigned index, TlutFormat format) {
    if (index >= palette.size()) throw GxError("GX texture index is outside its TLUT", 0x98);
    const auto word = palette[index];
    switch (format) {
        case TlutFormat::IA8: return intensity(word & 255, word >> 8);
        case TlutFormat::RGB565: return rgb565(word);
        case TlutFormat::RGB5A3: return rgb5a3(word);
    }
    throw GxError("unknown GX TLUT format", 0x98);
}

std::array<std::uint32_t, 4> cmpr_colors(const std::uint8_t* block) {
    const auto a = be16(block), b = be16(block + 2);
    const auto c0 = rgb565(a), c1 = rgb565(b);
    std::uint32_t c2 = 0xFF000000, c3 = a > b ? 0xFF000000 : 0;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        const auto x = c0 >> shift & 255, y = c1 >> shift & 255;
        // Dolphin's DXTBlend documents GX's 5:3 weighting instead of BC1's 2:1.
        c2 |= (a > b ? (5 * x + 3 * y) / 8 : std::midpoint(x, y)) << shift;
        c3 |= (a > b ? (3 * x + 5 * y) / 8 : std::midpoint(x, y)) << shift;
    }
    return {c0, c1, c2, c3};
}

std::uint32_t texel(TextureFormat format, const std::uint8_t* bytes, int i,
                    std::span<const std::uint16_t> palette, TlutFormat tlut_format) {
    switch (format) {
        case TextureFormat::I4: {
            const auto v = expand4(bytes[i / 2] >> (i % 2 == 0 ? 4 : 0) & 15);
            return intensity(v, v);
        }
        case TextureFormat::I8: return intensity(bytes[i], bytes[i]);
        case TextureFormat::IA4: return intensity(expand4(bytes[i] & 15), expand4(bytes[i] >> 4));
        case TextureFormat::IA8: return intensity(bytes[2 * i + 1], bytes[2 * i]);
        case TextureFormat::RGB565: return rgb565(be16(bytes + 2 * i));
        case TextureFormat::RGB5A3: return rgb5a3(be16(bytes + 2 * i));
        case TextureFormat::RGBA8: return rgba(bytes[2 * i + 1], bytes[2 * i + 32], bytes[2 * i + 33], bytes[2 * i]);
        case TextureFormat::C4: return paletted(palette, bytes[i / 2] >> (i % 2 == 0 ? 4 : 0) & 15, tlut_format);
        case TextureFormat::C8: return paletted(palette, bytes[i], tlut_format);
        case TextureFormat::C14X2: return paletted(palette, be16(bytes + 2 * i) & 0x3FFF, tlut_format);
        case TextureFormat::CMPR: break;
    }
    throw GxError("unexpected texture layout", 0x88);
}

}  // namespace

std::size_t palette_size(TextureFormat format) {
    switch (format) {
        case TextureFormat::C4: return 16;
        case TextureFormat::C8: return 256;
        case TextureFormat::C14X2: return 16384;
        default: return 0;
    }
}

std::size_t texture_size(TextureFormat format, int width, int height) {
    if (width < 1 || width > 1024 || height < 1 || height > 1024) {
        throw GxError("GX texture dimensions must be within 1..1024", 0x88);
    }
    const auto tile = tile_for(format);
    return static_cast<std::size_t>(((width + tile.width - 1) / tile.width) *
                                    ((height + tile.height - 1) / tile.height) * tile.bytes);
}

std::vector<std::uint32_t> decode_texture(TextureFormat format, int width, int height,
                                          std::span<const std::uint8_t> data,
                                          std::span<const std::uint16_t> tlut, TlutFormat tlut_format) {
    if (data.size() < texture_size(format, width, height)) throw GxError("truncated GX texture", 0x88);
    const auto tile = tile_for(format);
    std::vector<std::uint32_t> out(static_cast<std::size_t>(width * height));
    const std::uint8_t* bytes = data.data();
    for (int top = 0; top < height; top += tile.height) {
        for (int left = 0; left < width; left += tile.width, bytes += tile.bytes) {
#if defined(_M_X64) || defined(__SSE2__)
            if (format == TextureFormat::IA8 && left + 4 <= width && top + 4 <= height) {
                for (int y = 0; y < 4; ++y) {
                    const auto ai = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(bytes + 8 * y));
                    const auto intensity = _mm_srli_epi16(ai, 8);
                    const auto ia = _mm_or_si128(intensity, _mm_slli_epi16(ai, 8));
                    const auto pixels = _mm_unpacklo_epi16(_mm_or_si128(intensity, _mm_slli_epi16(intensity, 8)), ia);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(out.data() + (top + y) * width + left), pixels);
                }
                continue;
            }
            if (format == TextureFormat::I8 && left + 8 <= width && top + 4 <= height) {
                for (int y = 0; y < 4; ++y) {
                    const auto i = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(bytes + 8 * y));
                    const auto ii = _mm_unpacklo_epi8(i, i);
                    auto* dst = reinterpret_cast<__m128i*>(out.data() + (top + y) * width + left);
                    _mm_storeu_si128(dst, _mm_unpacklo_epi16(ii, ii));
                    _mm_storeu_si128(dst + 1, _mm_unpackhi_epi16(ii, ii));
                }
                continue;
            }
            if (format == TextureFormat::RGBA8 && left + 4 <= width && top + 4 <= height) {
                for (int y = 0; y < 4; ++y) {
                    const auto* row = bytes + y * 8;
                    const auto ar = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(row));
                    const auto gb = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(row + 32));
                    const auto argb = _mm_unpacklo_epi16(ar, gb);
                    const auto rgba = _mm_or_si128(_mm_srli_epi32(argb, 8), _mm_slli_epi32(argb, 24));
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(out.data() + (top + y) * width + left), rgba);
                }
                continue;
            }
#endif
            if (format == TextureFormat::CMPR) {
                for (int block = 0; block < 4; ++block) {
                    const auto* src = bytes + block * 8;
                    const auto colors = cmpr_colors(src);
                    const int x0 = left + block % 2 * 4, y0 = top + block / 2 * 4;
                    for (int y = 0; y < 4 && y0 + y < height; ++y) {
                        for (int x = 0; x < 4 && x0 + x < width; ++x) {
                            const auto index = src[4 + y] >> (6 - 2 * x) & 3;
                            out[static_cast<std::size_t>((y0 + y) * width + x0 + x)] = colors[index];
                        }
                    }
                }
            } else {
                for (int y = 0; y < tile.height && top + y < height; ++y) {
                    for (int x = 0; x < tile.width && left + x < width; ++x) {
                        out[static_cast<std::size_t>((top + y) * width + left + x)] =
                            texel(format, bytes, y * tile.width + x, tlut, tlut_format);
                    }
                }
            }
        }
    }
    return out;
}

}  // namespace ezy::gc::gx
