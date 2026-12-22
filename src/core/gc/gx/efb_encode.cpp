#include "gc/gx/efb_encode.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

#include "gc/gx/gx_state.hpp"

namespace ezy::gc::gx {

namespace {
std::string hex32(std::uint32_t value) {
    char b[11];
    std::snprintf(b, sizeof b, "0x%08X", value);
    return b;
}

constexpr std::uint32_t kRgb8Z24 = 0, kRgba6Z24 = 1, kRgb565Z16 = 2, kZ24 = 3;

struct Block {
    int width, height, bytes;
};
// The block of the copy's texture format (TexDecoder_GetBlockWidthInTexels / HeightInTexels).
Block block_of(EfbCopyFormat format) {
    switch (efb_copy_texture_format(format)) {
    case TextureFormat::I4: return {8, 8, 32};
    case TextureFormat::I8:
    case TextureFormat::IA4: return {8, 4, 32};
    case TextureFormat::RGBA8: return {4, 4, 64};
    default: return {4, 4, 32};
    }
}

int align_up(int v, int a) { return (v + a - 1) / a * a; }

std::uint32_t channel(std::uint32_t texel, int c) { return texel >> (8 * c) & 0xFF; }

// Rounds n / d (d 1, 2 or 4) to the nearest, halves to even: roundEven of the filtered value.
std::uint32_t round_even(std::uint32_t n, std::uint32_t d) {
    std::uint32_t q = n / d;
    const std::uint32_t r = n % d;
    if (2 * r > d || (2 * r == d && (q & 1))) ++q;
    return q;
}

// The rows the copy may read: [top, bottom], Dolphin's clamp_tb in pixels.
struct Rows {
    int top, bottom;
};
Rows clamp_rows(const TextureCopy& copy, Rect src) {
    return {copy.clamp_top ? src.y : 0, (copy.clamp_bottom ? src.y + src.height : kEfbHeight) - 1};
}

template<std::uint32_t Format>
std::uint32_t quantize_color(std::uint32_t rgba) {
    if constexpr (Format == kRgba6Z24) {
        return (rgba & 0xFCFCFCFCu) | (rgba >> 6 & 0x03030303u);
    } else if constexpr (Format == kRgb565Z16) {
        return 0xFF000000u | (rgba & 0x00F8FCF8u) | (rgba >> 5 & 0x00070007u) | (rgba >> 6 & 0x00000300u);
    } else {
        return rgba | 0xFF000000u;
    }
}

// SampleEFB0 for one row, in 8-bit RGBA (red in the low byte). The vertical filter
// reuses this row for its neighbouring output rows.
class Sampler {
public:
    Sampler(const TextureCopy& copy, Rect src, Rect area, std::span<const std::uint32_t> pixels)
        : copy_(copy), src_(src), area_(area), pixels_(pixels), rows_(clamp_rows(copy, src)) {}

    void sample_row(int ty, std::span<std::uint32_t> out) const {
        switch (copy_.efb_format) {
        case kRgba6Z24: sample_row<kRgba6Z24>(ty, out); break;
        case kRgb565Z16: sample_row<kRgb565Z16>(ty, out); break;
        case kZ24: sample_row<kZ24>(ty, out); break;
        default: sample_row<kRgb8Z24>(ty, out); break;
        }
    }

private:
    const std::uint32_t* row(int y) const {
        const auto clamped = std::clamp(y, rows_.top, rows_.bottom);
        return pixels_.data() + static_cast<std::size_t>(clamped - area_.y) * static_cast<std::size_t>(area_.width);
    }

    int column(int x) const { return std::clamp(x, 0, kEfbWidth - 1) - area_.x; }

    template<std::uint32_t Format>
    void sample_row(int ty, std::span<std::uint32_t> out) const {
        const int step = copy_.half ? 2 : 1;
        const int y = src_.y + step * ty + step - 1;
        const auto* lower = row(y);
        if constexpr (Format == kZ24) {
            int x = src_.x + step - 1;
            for (auto& texel : out) {
                const auto z = lower[column(x)];
                texel = 0xFF000000u | (z & 0xFFu) << 16 | (z & 0xFF00u) | (z >> 16 & 0xFFu);
                x += step;
            }
        } else if (!copy_.half) {
            int x = src_.x;
            for (auto& texel : out) texel = quantize_color<Format>(lower[column(x++)]);
        } else {
            // At a clamped edge both rows name the same pixel row, so averaging four taps
            // gives exactly the same value as averaging the two horizontal taps.
            const auto* upper = row(y - 1);
            int x = src_.x;
#if defined(_M_X64) || defined(__SSE2__)
            // Each vector holds four source pixels. Widen before summing so all
            // four samples participate in one round-to-even, including alpha.
            const auto pairs = [](__m128i pixels) {
                const auto zero = _mm_setzero_si128();
                const auto lo = _mm_unpacklo_epi8(pixels, zero);
                const auto hi = _mm_unpackhi_epi8(pixels, zero);
                return _mm_add_epi16(_mm_unpacklo_epi64(lo, hi), _mm_unpackhi_epi64(lo, hi));
            };
            while (out.size() >= 4 && x <= kEfbWidth - 8 && x - area_.x <= area_.width - 8) {
                const auto two = [&](int offset) {
                    const auto pos = x - area_.x + offset;
                    auto sum = _mm_add_epi16(pairs(_mm_loadu_si128(reinterpret_cast<const __m128i*>(upper + pos))),
                                             pairs(_mm_loadu_si128(reinterpret_cast<const __m128i*>(lower + pos))));
                    if constexpr (Format != kRgb8Z24) {
                        const auto one = _mm_set1_epi16(1);
                        const auto odd = _mm_and_si128(_mm_srli_epi16(sum, 2), one);
                        sum = _mm_add_epi16(sum, _mm_add_epi16(one, odd));
                    }
                    return _mm_srli_epi16(sum, 2);
                };
                auto packed = _mm_packus_epi16(two(0), two(4));
                if constexpr (Format == kRgba6Z24) {
                    packed = _mm_or_si128(_mm_and_si128(packed, _mm_set1_epi8(-4)),
                                          _mm_and_si128(_mm_srli_epi16(packed, 6), _mm_set1_epi32(0x03030303)));
                } else if constexpr (Format == kRgb565Z16) {
                    const auto rb = _mm_and_si128(_mm_srli_epi32(packed, 5), _mm_set1_epi32(0x00070007));
                    const auto g = _mm_and_si128(_mm_srli_epi32(packed, 6), _mm_set1_epi32(0x00000300));
                    packed = _mm_or_si128(_mm_and_si128(packed, _mm_set1_epi32(0x00F8FCF8)),
                                          _mm_or_si128(rb, _mm_or_si128(g, _mm_set1_epi32(~0x00FFFFFF))));
                } else {
                    packed = _mm_or_si128(packed, _mm_set1_epi32(~0x00FFFFFF));
                }
                _mm_storeu_si128(reinterpret_cast<__m128i*>(out.data()), packed);
                out = out.subspan(4);
                x += 8;
            }
#endif
            for (auto& texel : out) {
                const int left = column(x), right = column(x + 1);
                const auto a = upper[left], b = upper[right], c = lower[left], d = lower[right];
                std::uint32_t rgba = 0;
                for (int ch = 0; ch < 4; ++ch) {
                    const auto sum = channel(a, ch) + channel(b, ch) + channel(c, ch) + channel(d, ch);
                    const auto avg = Format == kRgb8Z24 ? sum / 4 : round_even(sum, 4);
                    rgba |= avg << (8 * ch);
                }
                texel = quantize_color<Format>(rgba);
                x += 2;
            }
        }
    }

    const TextureCopy& copy_;
    Rect src_, area_;
    std::span<const std::uint32_t> pixels_;
    Rows rows_;
};

[[noreturn]] void encode_error(std::uint32_t dest, const std::string& what) {
    throw GxError("EFB copy to a texture at " + hex32(dest) + ": " + what, dest);
}
}  // namespace

EfbCopyFormat efb_copy_format(std::uint32_t copy, std::uint32_t at) {
    const std::uint32_t fmt = copy >> 3 & 0xF;
    const std::uint32_t real = fmt / 2 + (fmt & 1) * 8;
    if (real > static_cast<std::uint32_t>(EfbCopyFormat::GB8)) {
        throw GxError("EFB copy at " + hex32(at) + " to a texture of copy format " + std::to_string(real) +
                          " (UPE_Copy bits 3-6 = " + std::to_string(fmt) + ") is not modelled",
                      at);
    }
    return static_cast<EfbCopyFormat>(real);
}

TextureFormat efb_copy_texture_format(EfbCopyFormat format) {
    switch (format) {
    case EfbCopyFormat::R4: return TextureFormat::I4;
    case EfbCopyFormat::RA4: return TextureFormat::IA4;
    case EfbCopyFormat::RA8:
    case EfbCopyFormat::RG8:
    case EfbCopyFormat::GB8: return TextureFormat::IA8;
    case EfbCopyFormat::RGB565: return TextureFormat::RGB565;
    case EfbCopyFormat::RGB5A3: return TextureFormat::RGB5A3;
    case EfbCopyFormat::RGBA8: return TextureFormat::RGBA8;
    default: return TextureFormat::I8;  // R8_0x1, R8, G8, B8, A8
    }
}

TextureCopySize texture_copy_size(const TextureCopy& copy, Rect src) {
    TextureCopySize s;
    s.width = copy.half ? src.width / 2 : src.width;
    s.height = copy.half ? src.height / 2 : src.height;
    const Block b = block_of(copy.format);
    s.padded_width = align_up(s.width, b.width);
    s.padded_height = align_up(s.height, b.height);
    return s;
}

Rect texture_copy_area(const TextureCopy& copy, Rect src) {
    const TextureCopySize s = texture_copy_size(copy, src);
    const int step = copy.half ? 2 : 1;
    const Rows rows = clamp_rows(copy, src);
    // Columns: src.x .. src.x + padded_width * step - 1. Rows: one sample above the first texel
    // to one below the last (with half_scale, the second row of that sample).
    const int x0 = std::clamp(src.x, 0, kEfbWidth - 1);
    const int x1 = std::clamp(src.x + s.padded_width * step - 1, 0, kEfbWidth - 1);
    const int y0 = std::clamp(src.y - step, rows.top, rows.bottom);
    const int y1 = std::clamp(src.y + s.padded_height * step + step - 1, rows.top, rows.bottom);
    return Rect{x0, y0, x1 - x0 + 1, y1 - y0 + 1};
}

std::vector<std::uint32_t> sample_texture_copy(const TextureCopy& copy, Rect src, Rect area,
                                               std::span<const std::uint32_t> pixels) {
    if (src.width < 0 || src.height < 0 || src.width > kEfbWidth || src.height > kEfbHeight)
        throw GxError("invalid EFB copy dimensions", 0x52);
    const auto size = texture_copy_size(copy, src);
    std::vector<std::uint32_t> texels(static_cast<std::size_t>(size.padded_width) * size.padded_height);
    sample_texture_into(copy, src, area, pixels, texels);
    return texels;
}

void sample_texture_into(const TextureCopy& copy, Rect src, Rect area,
                         std::span<const std::uint32_t> pixels, std::span<std::uint32_t> texels) {
    if (area != texture_copy_area(copy, src) ||
        pixels.size() != static_cast<std::size_t>(area.width) * static_cast<std::size_t>(area.height)) {
        throw GxError("EFB copy to a texture: " + std::to_string(pixels.size()) + " EFB pixels for a " +
                          std::to_string(area.width) + "x" + std::to_string(area.height) + " area that is not the copy's",
                      0x52);
    }
    const TextureCopySize s = texture_copy_size(copy, src);
    const Sampler sampler(copy, src, area, pixels);
    const auto width = static_cast<std::size_t>(s.padded_width);
    if (texels.size() != width * static_cast<std::size_t>(s.padded_height))
        throw GxError("wrong texture copy output size", 0x52);
    if (texels.empty()) return;
    const auto output_row = [&](int y) {
        return std::span(texels).subspan(static_cast<std::size_t>(y) * width, width);
    };
    if (copy.filter == std::array<std::uint32_t, 3>{0, 64, 0} && copy.gamma == 1.0f && !copy.intensity) {
        for (int y = 0; y < s.padded_height; ++y) sampler.sample_row(y, output_row(y));
        return;
    }

    // Gamma: round(pow(c / 255, 1 / gamma) * 255) per value, as the shader computes it.
    std::array<std::uint32_t, 256> gamma{};
    for (std::uint32_t c = 0; c < 256; ++c) {
        gamma[c] = copy.gamma == 1.0f ? c
                                      : static_cast<std::uint32_t>(std::round(
                                            std::pow(static_cast<float>(c) / 255.0f, 1.0f / copy.gamma) * 255.0f));
    }
    std::vector<std::uint32_t> rows(3 * width);
    std::array<int, 3> row_indices{-2, -2, -2};
    const auto sample_row = [&](int y) {
        const auto slot = static_cast<std::size_t>((y + 1) % 3);
        auto row = std::span(rows).subspan(slot * width, width);
        if (row_indices[slot] != y) {
            sampler.sample_row(y, row);
            row_indices[slot] = y;
        }
        return row;
    };
    for (int ty = 0; ty < s.padded_height; ++ty) {
        const auto row = sample_row(ty);
        const auto above = copy.filter[0] == 0 ? row : sample_row(ty - 1);
        const auto below = copy.filter[2] == 0 ? row : sample_row(ty + 1);
        auto out = output_row(ty);
        std::size_t tx = 0;
#if defined(_M_X64) || defined(__SSE2__)
        // With at most 256 units of filter weight, a 16-bit channel sum cannot
        // overflow. Retain the GPU's nine-bit wrap and the original alpha.
        if (!copy.intensity && copy.gamma == 1.f &&
            copy.filter[0] <= 64 && copy.filter[1] <= 128 && copy.filter[2] <= 64) {
            const auto zero = _mm_setzero_si128();
            const auto weight = [&](unsigned i) { return _mm_set1_epi16(static_cast<short>(copy.filter[i])); };
            const auto a = weight(0), b = weight(1), c = weight(2);
            const auto filter = [&](__m128i top, __m128i middle, __m128i bottom) {
                auto sum = _mm_add_epi16(_mm_mullo_epi16(top, a), _mm_mullo_epi16(bottom, c));
                sum = _mm_add_epi16(sum, _mm_mullo_epi16(middle, b));
                return _mm_and_si128(_mm_srli_epi16(sum, 6), _mm_set1_epi16(511));
            };
            for (; tx + 4 <= width; tx += 4) {
                const auto get = [&](auto input) {
                    return _mm_loadu_si128(reinterpret_cast<const __m128i*>(input.data() + tx));
                };
                const auto t = get(above), m = get(row), d = get(below);
                const auto lo = filter(_mm_unpacklo_epi8(t, zero), _mm_unpacklo_epi8(m, zero), _mm_unpacklo_epi8(d, zero));
                const auto hi = filter(_mm_unpackhi_epi8(t, zero), _mm_unpackhi_epi8(m, zero), _mm_unpackhi_epi8(d, zero));
                const auto alpha = _mm_set1_epi32(~0x00FFFFFF);
                const auto rgb = _mm_andnot_si128(alpha, _mm_packus_epi16(lo, hi));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(out.data() + tx), _mm_or_si128(rgb, _mm_and_si128(m, alpha)));
            }
        }
#endif
        for (; tx < width; ++tx) {
            std::uint32_t c[3];
            for (int ch = 0; ch < 3; ++ch) {
                const std::uint32_t v = (channel(above[tx], ch) * copy.filter[0] + channel(row[tx], ch) * copy.filter[1] +
                                         channel(below[tx], ch) * copy.filter[2]) >> 6;
                c[ch] = gamma[std::min(v & 0x1FFu, 255u)];
            }
            if (copy.intensity) {
                const auto yuv = [](int r, int g, int b, int k) {
                    const auto v = static_cast<std::uint32_t>(r + g + b + k * 256);
                    return (v >> 8) + (v >> 7 & 1);
                };
                const auto r = static_cast<int>(c[0]), g = static_cast<int>(c[1]), b = static_cast<int>(c[2]);
                c[0] = yuv(66 * r, 129 * g, 25 * b, 16);
                c[1] = yuv(-38 * r, -74 * g, 112 * b, 128);
                c[2] = yuv(112 * r, -94 * g, -18 * b, 128);
            }
            out[tx] = (row[tx] & 0xFF000000u) | c[2] << 16 | c[1] << 8 | c[0];
        }
    }
}

void encode_efb_copy(EfbCopyFormat format, std::span<const std::uint32_t> texels, int padded_width,
                     int padded_height, std::span<std::uint8_t> mem1, std::uint32_t dest, std::uint32_t stride,
                     Mem1Writes writes) {
    const Block b = block_of(format);
    if (padded_width <= 0 || padded_height <= 0 || padded_width % b.width != 0 || padded_height % b.height != 0) {
        encode_error(dest, std::to_string(padded_width) + "x" + std::to_string(padded_height) +
                               " texels are not whole blocks of " + std::to_string(b.width) + "x" +
                               std::to_string(b.height));
    }
    if (texels.size() != static_cast<std::size_t>(padded_width) * static_cast<std::size_t>(padded_height)) {
        encode_error(dest, std::to_string(texels.size()) + " texels for " + std::to_string(padded_width) + "x" +
                               std::to_string(padded_height));
    }
    const auto blocks_x = static_cast<std::uint64_t>(padded_width / b.width);
    const auto blocks_y = static_cast<std::uint64_t>(padded_height / b.height);
    const std::uint64_t row_bytes = blocks_x * static_cast<std::uint64_t>(b.bytes);
    if (dest + (blocks_y - 1) * stride + row_bytes > mem1.size()) {
        encode_error(dest, std::to_string(blocks_y) + " rows of " + std::to_string(row_bytes) + " bytes, stride " +
                               std::to_string(stride) + ", run past MEM1");
    }
    writes.note(dest, static_cast<std::size_t>((blocks_y - 1) * stride + row_bytes));
    for (std::uint64_t by = 0; by < blocks_y; ++by) {
        for (std::uint64_t bx = 0; bx < blocks_x; ++bx) {
            std::uint8_t* out = mem1.data() + dest + by * stride + bx * static_cast<std::uint64_t>(b.bytes);
#if defined(_M_X64) || defined(__SSE2__)
            if (format == EfbCopyFormat::A8) {
                const auto* first = texels.data() + by * 4 * padded_width + bx * 8;
                for (unsigned row = 0; row < 4; ++row) {
                    const auto* p = first + row * padded_width;
                    const auto lo = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
                    const auto hi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 4));
                    const auto a = _mm_packs_epi32(_mm_srli_epi32(lo, 24), _mm_srli_epi32(hi, 24));
                    _mm_storel_epi64(reinterpret_cast<__m128i*>(out + row * 8), _mm_packus_epi16(a, a));
                }
                continue;
            }
            // Four 16-bit texels per row. RGBA8 has a second green/blue plane.
            if (format == EfbCopyFormat::RGBA8 || format == EfbCopyFormat::RA8 ||
                format == EfbCopyFormat::RG8 || format == EfbCopyFormat::RGB565) {
                const auto* first = texels.data() + by * 4 * padded_width + bx * 4;
                const auto mask = _mm_set1_epi32(255);
                for (unsigned row = 0; row < 4; ++row) {
                    const auto v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(first + row * padded_width));
                    auto pair = v;  // RG8 stores G then R.
                    if (format == EfbCopyFormat::RGB565) {
                        const auto r = _mm_slli_epi32(_mm_and_si128(v, _mm_set1_epi32(0xF8)), 8);
                        const auto g = _mm_and_si128(_mm_srli_epi32(v, 5), _mm_set1_epi32(0x7E0));
                        const auto blue = _mm_and_si128(_mm_srli_epi32(v, 19), _mm_set1_epi32(31));
                        pair = _mm_or_si128(r, _mm_or_si128(g, blue));
                    }
                    if (format == EfbCopyFormat::RGBA8 || format == EfbCopyFormat::RA8) {
                        pair = _mm_or_si128(_mm_srli_epi32(v, 24), _mm_slli_epi32(_mm_and_si128(v, mask), 8));
                    } else {
                        pair = _mm_or_si128(_mm_srli_epi16(pair, 8), _mm_slli_epi16(pair, 8));
                    }
                    const auto pack = [](__m128i x) {
                        const auto sx = _mm_srai_epi32(_mm_slli_epi32(x, 16), 16);
                        return _mm_packs_epi32(sx, sx);
                    };
                    _mm_storel_epi64(reinterpret_cast<__m128i*>(out + row * 8), pack(pair));
                    if (format == EfbCopyFormat::RGBA8)
                        _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 32 + row * 8), pack(_mm_srli_epi32(v, 8)));
                }
                continue;
            }
#endif
            int i = 0;  // texel index in the block, row-major
            for (int y = 0; y < b.height; ++y) {
                for (int x = 0; x < b.width; ++x, ++i) {
                    const std::uint32_t t = texels[static_cast<std::size_t>(by * static_cast<std::uint64_t>(b.height) + static_cast<std::uint64_t>(y)) *
                                                       static_cast<std::size_t>(padded_width) +
                                                   static_cast<std::size_t>(bx * static_cast<std::uint64_t>(b.width) + static_cast<std::uint64_t>(x))];
                    const std::uint32_t r = channel(t, 0), g = channel(t, 1), bl = channel(t, 2), a = channel(t, 3);
                    const auto u = static_cast<std::size_t>(i);
                    const auto put16 = [&](std::uint32_t v) {
                        out[2 * u] = static_cast<std::uint8_t>(v >> 8);
                        out[2 * u + 1] = static_cast<std::uint8_t>(v);
                    };
                    switch (format) {
                    case EfbCopyFormat::R4:
                        if (i % 2 == 0) out[u / 2] = static_cast<std::uint8_t>(r & 0xF0);
                        else out[u / 2] = static_cast<std::uint8_t>(out[u / 2] | r >> 4);
                        break;
                    case EfbCopyFormat::R8_0x1:
                    case EfbCopyFormat::R8: out[u] = static_cast<std::uint8_t>(r); break;
                    case EfbCopyFormat::G8: out[u] = static_cast<std::uint8_t>(g); break;
                    case EfbCopyFormat::B8: out[u] = static_cast<std::uint8_t>(bl); break;
                    case EfbCopyFormat::A8: out[u] = static_cast<std::uint8_t>(a); break;
                    case EfbCopyFormat::RA4: out[u] = static_cast<std::uint8_t>((a & 0xF0) | r >> 4); break;
                    case EfbCopyFormat::RA8: put16(a << 8 | r); break;
                    case EfbCopyFormat::RG8: put16(g << 8 | r); break;
                    case EfbCopyFormat::GB8: put16(bl << 8 | g); break;
                    case EfbCopyFormat::RGB565: put16((r >> 3) << 11 | (g >> 2) << 5 | bl >> 3); break;
                    case EfbCopyFormat::RGB5A3:
                        put16(a > 223 ? 0x8000 | (r >> 3) << 10 | (g >> 3) << 5 | bl >> 3
                                      : (a >> 5) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | bl >> 4);
                        break;
                    case EfbCopyFormat::RGBA8:
                        out[2 * u] = static_cast<std::uint8_t>(a);
                        out[2 * u + 1] = static_cast<std::uint8_t>(r);
                        out[32 + 2 * u] = static_cast<std::uint8_t>(g);
                        out[32 + 2 * u + 1] = static_cast<std::uint8_t>(bl);
                        break;
                    }
                }
            }
        }
    }
}

}  // namespace ezy::gc::gx
