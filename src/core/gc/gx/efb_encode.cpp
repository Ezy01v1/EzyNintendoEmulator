#include "gc/gx/efb_encode.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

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

// SampleEFB0: one sample of texel (tx, ty) with the vertical offset `dy` (-1, 0, 1 samples),
// as 8-bit RGBA (r in bits 0-7).
class Sampler {
public:
    Sampler(const TextureCopy& copy, Rect src, Rect area, std::span<const std::uint32_t> pixels)
        : copy_(copy), src_(src), area_(area), pixels_(pixels), rows_(clamp_rows(copy, src)) {}

    std::uint32_t sample(int tx, int ty, int dy) const {
        const bool depth = copy_.efb_format == kZ24;
        int cols[2], rows[2];
        int ncols = 1, nrows = 1;
        if (!copy_.half) {
            cols[0] = clamp_col(src_.x + tx);
            rows[0] = std::clamp(src_.y + ty + dy, rows_.top, rows_.bottom);
        } else {
            // The corner (x, v) between pixels x - 1, x and rows v - 1, v.
            const int x = src_.x + 2 * tx + 1, v = src_.y + 2 * ty + 1 + 2 * dy;
            if (depth) {  // point sampling at the corner reads pixel (x, v)
                cols[0] = clamp_col(x);
                rows[0] = std::clamp(v, rows_.top, rows_.bottom);
            } else {
                cols[0] = clamp_col(x - 1), cols[1] = clamp_col(x), ncols = 2;
                // clamp_tb clamps v to a row's centre: that row alone.
                if (v <= rows_.top) {
                    rows[0] = rows_.top;
                } else if (v > rows_.bottom) {
                    rows[0] = rows_.bottom;
                } else {
                    rows[0] = v - 1, rows[1] = v, nrows = 2;
                }
            }
        }
        if (depth) {
            const std::uint32_t z = at(cols[0], rows[0]) & 0xFFFFFF;
            return 0xFF000000u | (z & 0xFF) << 16 | (z >> 8 & 0xFF) << 8 | z >> 16;
        }
        std::uint32_t sum[4]{};
        for (int r = 0; r < nrows; ++r)
            for (int c = 0; c < ncols; ++c) {
                const std::uint32_t p = at(cols[c], rows[r]);
                for (int ch = 0; ch < 4; ++ch) sum[ch] += channel(p, ch);
            }
        const auto n = static_cast<std::uint32_t>(nrows * ncols);
        std::uint32_t out[4];
        for (int ch = 0; ch < 4; ++ch) {
            switch (copy_.efb_format) {
            case kRgba6Z24: {  // RGBA8ToRGBA6
                const std::uint32_t v = round_even(sum[ch], n);
                out[ch] = (v & 0xFC) | v >> 6;
                break;
            }
            case kRgb565Z16: {  // RGBA8ToRGB565
                const std::uint32_t v = round_even(sum[ch], n);
                out[ch] = ch == 3 ? 255 : ch == 1 ? (v & 0xFC) | v >> 6 : (v & 0xF8) | v >> 5;
                break;
            }
            default:  // RGBA8ToRGB8, then uint4(tex_sample * 255.0) truncates
                out[ch] = ch == 3 ? 255 : sum[ch] / n;
            }
        }
        return out[3] << 24 | out[2] << 16 | out[1] << 8 | out[0];
    }

private:
    static int clamp_col(int x) { return std::clamp(x, 0, kEfbWidth - 1); }
    std::uint32_t at(int x, int y) const {
        return pixels_[static_cast<std::size_t>(y - area_.y) * static_cast<std::size_t>(area_.width) +
                       static_cast<std::size_t>(x - area_.x)];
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
    if (area != texture_copy_area(copy, src) ||
        pixels.size() != static_cast<std::size_t>(area.width) * static_cast<std::size_t>(area.height)) {
        throw GxError("EFB copy to a texture: " + std::to_string(pixels.size()) + " EFB pixels for a " +
                          std::to_string(area.width) + "x" + std::to_string(area.height) + " area that is not the copy's",
                      0x52);
    }
    const TextureCopySize s = texture_copy_size(copy, src);
    const Sampler sampler(copy, src, area, pixels);
    // Gamma: round(pow(c / 255, 1 / gamma) * 255) per value, as the shader computes it.
    std::array<std::uint32_t, 256> gamma{};
    for (std::uint32_t c = 0; c < 256; ++c) {
        gamma[c] = copy.gamma == 1.0f ? c
                                      : static_cast<std::uint32_t>(std::round(
                                            std::pow(static_cast<float>(c) / 255.0f, 1.0f / copy.gamma) * 255.0f));
    }
    std::vector<std::uint32_t> texels;
    texels.reserve(static_cast<std::size_t>(s.padded_width) * static_cast<std::size_t>(s.padded_height));
    for (int ty = 0; ty < s.padded_height; ++ty) {
        for (int tx = 0; tx < s.padded_width; ++tx) {
            const std::uint32_t above = sampler.sample(tx, ty, -1), row = sampler.sample(tx, ty, 0),
                                below = sampler.sample(tx, ty, 1);
            std::uint32_t c[3];
            for (int ch = 0; ch < 3; ++ch) {
                const std::uint32_t v = (channel(above, ch) * copy.filter[0] + channel(row, ch) * copy.filter[1] +
                                         channel(below, ch) * copy.filter[2]) >> 6;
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
            texels.push_back((row & 0xFF000000u) | c[2] << 16 | c[1] << 8 | c[0]);
        }
    }
    return texels;
}

void encode_efb_copy(EfbCopyFormat format, std::span<const std::uint32_t> texels, int padded_width,
                     int padded_height, std::span<std::uint8_t> mem1, std::uint32_t dest, std::uint32_t stride) {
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
    for (std::uint64_t by = 0; by < blocks_y; ++by) {
        for (std::uint64_t bx = 0; bx < blocks_x; ++bx) {
            std::uint8_t* out = mem1.data() + dest + by * stride + bx * static_cast<std::uint64_t>(b.bytes);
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
