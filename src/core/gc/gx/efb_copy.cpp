#include "gc/gx/efb_copy.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "gc/gx/deferred_copies.hpp"
#include "gc/gx/efb_encode.hpp"
#include "gc/gx/gx_state.hpp"

namespace ezy::gc::gx {

namespace {
// BP registers the copy reads (BPMemory.h).
constexpr std::uint8_t kBpZMode = 0x40, kBpBlendMode = 0x41, kBpZControl = 0x43, kBpSrcXY = 0x49, kBpSrcWH = 0x4A,
                       kBpDest = 0x4B, kBpStride = 0x4D, kBpYScale = 0x4E, kBpClearAr = 0x4F, kBpClearGb = 0x50,
                       kBpClearZ = 0x51, kBpFilter0 = 0x53, kBpFilter1 = 0x54;
// UPE_Copy bits.
constexpr std::uint32_t kScaleInvert = 1u << 10, kClear = 1u << 11, kToXfb = 1u << 14;
// PixelFormat (BP 0x43 bits 0-2).
constexpr std::uint32_t kRgb8Z24 = 0, kRgba6Z24 = 1, kRgb565Z16 = 2, kZ24 = 3;
// UPE_Copy gamma (bits 7-8): Dolphin's s_gammaLUT.
constexpr float kGamma[4] = {1.0f, 1.7f, 2.2f, 2.2f};

// The seven copy filter coefficients of BP 0x53 (bits 0-23) and 0x54 (bits 0-17).
std::array<std::uint32_t, 7> filter_weights(const State& state) {
    const std::uint32_t f0 = state.bp(kBpFilter0), f1 = state.bp(kBpFilter1);
    return {f0 & 0x3F, f0 >> 6 & 0x3F, f0 >> 12 & 0x3F, f0 >> 18 & 0x3F, f1 & 0x3F, f1 >> 6 & 0x3F, f1 >> 12 & 0x3F};
}

std::string hex32(std::uint32_t value) {
    char b[11];
    std::snprintf(b, sizeof b, "0x%08X", value);
    return b;
}

// n / d rounded to the nearest integer, halves to even (d > 0).
std::int64_t round_ne(std::int64_t n, std::int64_t d) {
    std::int64_t q = n / d, r = n % d;
    if (r < 0) --q, r += d;  // floor division
    if (2 * r > d || (2 * r == d && (q & 1))) ++q;
    return q;
}

// The encoder's output: value / 256 in a UNORM8 target, round(value * 255 / 256).
std::uint8_t unorm_byte(std::int64_t value) {
    return static_cast<std::uint8_t>(std::clamp<std::int64_t>(round_ne(value * 255, 256), 0, 255));
}

void check_xfb_area(std::size_t mem1_size, std::uint32_t dest, std::uint32_t stride, std::uint32_t rows,
                    std::uint32_t row_bytes) {
    if (std::uint64_t{dest} + std::uint64_t{rows - 1} * stride + row_bytes > mem1_size) {
        throw GxError("EFB copy to the XFB at " + hex32(dest) + " (" + std::to_string(rows) + " rows of " +
                          std::to_string(row_bytes) + " bytes, stride " + std::to_string(stride) + ") runs past MEM1",
                      dest);
    }
}

void check_even(Rect src, std::uint32_t dest) {
    if (src.width % 2 != 0) {
        throw GxError("EFB copy to the XFB at " + hex32(dest) + " of an odd width (" + std::to_string(src.width) +
                          " pixels) is not modelled",
                      dest);
    }
}

// A copy of `rect` to a texture (efb_encode.hpp), with the copy registers.
void copy_to_texture(const State& state, Backend& backend, std::span<std::uint8_t> mem1, std::uint32_t copy, Rect rect,
                     std::uint32_t at, Mem1Writes writes, DeferredCopies* deferred) {
    TextureCopy tc;
    tc.format = efb_copy_format(copy, at);
    tc.efb_format = state.bp(kBpZControl) & 7;
    if (tc.efb_format > kZ24) {
        throw GxError("EFB copy at " + hex32(at) + " to a texture with pixel format " + std::to_string(tc.efb_format) +
                          " is not modelled",
                      at);
    }
    tc.intensity = (copy >> 15 & 1) != 0 && (copy >> 16 & 1) != 0;
    tc.half = (copy >> 9 & 1) != 0;
    tc.gamma = kGamma[(copy >> 7) & 3];
    const auto w = filter_weights(state);
    tc.filter = {w[0] + w[1], w[2] + w[3] + w[4], w[5] + w[6]};
    tc.clamp_top = (copy & 1) != 0;
    tc.clamp_bottom = (copy >> 1 & 1) != 0;
    const TextureCopySize size = texture_copy_size(tc, rect);
    if (size.padded_width == 0 || size.padded_height == 0) return;  // a half-size copy of one pixel
    if (deferred) {
        const std::uint32_t dest = state.bp(kBpDest) << 5, stride = state.bp(kBpStride) << 5;
        const std::size_t span = std::size_t{stride} * static_cast<unsigned>(size.padded_height);  // more than enough
        if (const auto bytes = deferred->defer_texture(tc, rect, dest, stride)) {
            writes.note(dest, bytes);
            return;
        }
        if (dest < mem1.size()) deferred->prepare_write(dest, std::min(span, mem1.size() - dest));
    }
    const Rect area = texture_copy_area(tc, rect);
    const auto scratch = [](std::vector<std::uint32_t>& buffer, int w, int h) {
        const auto count = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
        if (buffer.size() < count) buffer.resize(count);
        return std::span(buffer).first(count);
    };
    const auto pixels = backend.read_texture_pixels(area, tc.efb_format == kZ24,
                                                    scratch(backend.readback_pixels, area.width, area.height));
    auto texels = scratch(backend.filtered_texels, size.padded_width, size.padded_height);
    sample_texture_into(tc, rect, area, pixels, texels);
    encode_efb_copy(tc.format, texels, size.padded_width, size.padded_height, mem1,
                    state.bp(kBpDest) << 5, state.bp(kBpStride) << 5, writes);
}

// ClearScreen (BPFunctions.cpp) for the copy's rectangle.
void clear_screen(const State& state, Backend& backend, Rect rect) {
    bool color = (state.bp(kBpBlendMode) & 0x08) != 0, alpha = (state.bp(kBpBlendMode) & 0x10) != 0;
    const bool depth = (state.bp(kBpZMode) & 0x10) != 0;
    const std::uint32_t format = state.bp(kBpZControl) & 7;
    if (format == kRgb8Z24 || format == kRgb565Z16 || format == kZ24) alpha = false;
    if (!color && !alpha && !depth) return;
    std::uint32_t argb = (state.bp(kBpClearAr) & 0xFFFF) << 16 | (state.bp(kBpClearGb) & 0xFFFF);
    std::uint32_t z = state.bp(kBpClearZ) & 0xFFFFFF;
    if (format == kRgba6Z24) {  // RGBA8ToRGBA6ToRGBA8
        argb &= 0xFCFCFCFCu;
        argb |= (argb >> 6) & 0x03030303u;
    } else if (format == kRgb565Z16) {  // RGBA8ToRGB565ToRGBA8, Z24ToZ16ToZ24
        argb &= 0x00F8FCF8u;
        argb |= (argb >> 5) & 0x00070007u;
        argb |= (argb >> 6) & 0x00000300u;
        argb |= 0xFF000000u;
        z = (z & 0xFFFF00u) | (z >> 16);
    }
    // 0xAARRGGBB to the interface's 0xAABBGGRR.
    const std::uint32_t rgba = (argb & 0xFF00FF00u) | (argb >> 16 & 0xFF) | (argb & 0xFF) << 16;
    backend.clear(rect, rgba, z, color, alpha, depth);
}
}  // namespace

std::uint32_t xfb_copy_rows(int src_height, float y_scale) {
    return static_cast<std::uint32_t>(1.0f + static_cast<float>(src_height - 1) * y_scale);
}

std::array<std::uint32_t, 256> xfb_levels(float gamma, std::uint32_t filter_sum) {
    // Copy filter (all of it on the row itself) and gamma, per 8-bit channel.
    std::array<std::uint32_t, 256> level{};
    for (std::uint32_t c = 0; c < 256; ++c) {
        std::uint32_t v = std::min<std::uint32_t>(((c * filter_sum) >> 6) & 0x1FF, 255);
        if (gamma != 1.0f) {
            v = static_cast<std::uint32_t>(std::round(std::pow(static_cast<float>(v) / 255.0f, 1.0f / gamma) * 255.0f));
        }
        level[c] = v;
    }
    return level;
}

int xfb_source_row(std::uint32_t row, float y_scale, int height) {
    const float at = (static_cast<float>(row) + 0.5f) / y_scale;
    return at >= static_cast<float>(height) ? height - 1 : static_cast<int>(at);
}

void write_xfb_copy(std::span<std::uint8_t> mem1, std::uint32_t dest, std::uint32_t stride_bytes, Rect src,
                    float y_scale, std::span<const std::uint32_t> rgba, float gamma, std::uint32_t filter_sum) {
    check_even(src, dest);
    if (src.width <= 0 || src.height <= 0 || rgba.size() != static_cast<std::size_t>(src.width) * static_cast<std::size_t>(src.height)) {
        throw GxError("EFB copy to the XFB at " + hex32(dest) + ": " + std::to_string(rgba.size()) +
                          " pixels for a " + std::to_string(src.width) + "x" + std::to_string(src.height) + " rectangle",
                      dest);
    }
    const std::uint32_t rows = xfb_copy_rows(src.height, y_scale);
    const auto width = static_cast<std::uint32_t>(src.width);
    check_xfb_area(mem1.size(), dest, stride_bytes, rows, 2 * width);

    const auto level = xfb_levels(gamma, filter_sum);
    for (std::uint32_t row = 0; row < rows; ++row) {
        // WriteSwizzler: the source row is floor((row + 0.5) / y_scale), clamped.
        const int src_row = xfb_source_row(row, y_scale, src.height);
        const std::uint32_t* in = rgba.data() + static_cast<std::size_t>(src_row) * width;
        std::uint8_t* out = mem1.data() + dest + std::size_t{row} * stride_bytes;
        for (std::uint32_t x = 0; x < width; x += 2) {
            const std::uint32_t p0 = in[x], p1 = in[x + 1];
            const std::int64_t r0 = level[p0 & 0xFF], g0 = level[(p0 >> 8) & 0xFF], b0 = level[(p0 >> 16) & 0xFF];
            const std::int64_t r1 = level[p1 & 0xFF], g1 = level[(p1 >> 8) & 0xFF], b1 = level[(p1 >> 16) & 0xFF];
            // WriteXFBEncoder with colours c / 255, the average (c0 + c1) / 2: exact rationals.
            const std::int64_t y0 = round_ne(66 * r0 + 129 * g0 + 25 * b0, 255) + 16;
            const std::int64_t y1 = round_ne(66 * r1 + 129 * g1 + 25 * b1, 255) + 16;
            const std::int64_t u = round_ne(-38 * (r0 + r1) - 74 * (g0 + g1) + 112 * (b0 + b1), 510) + 128;
            const std::int64_t v = round_ne(112 * (r0 + r1) - 94 * (g0 + g1) - 18 * (b0 + b1), 510) + 128;
            out[2 * x] = unorm_byte(y0);
            out[2 * x + 1] = unorm_byte(u);
            out[2 * x + 2] = unorm_byte(y1);
            out[2 * x + 3] = unorm_byte(v);
        }
    }
}

void efb_copy(const State& state, Backend& backend, std::span<std::uint8_t> mem1, std::uint32_t copy,
              std::uint32_t at, Mem1Writes writes, DeferredCopies* deferred) {
    if (deferred) deferred->begin_copy();
    const std::uint32_t xy = state.bp(kBpSrcXY), wh = state.bp(kBpSrcWH);
    const int x = static_cast<int>(xy & 0x3FF), y = static_cast<int>((xy >> 10) & 0x3FF);
    if (x >= kEfbWidth || y >= kEfbHeight) return;  // Dolphin: not a sane rectangle, ignored
    const int right = std::min(x + static_cast<int>(wh & 0x3FF) + 1, kEfbWidth);
    const int bottom = std::min(y + static_cast<int>((wh >> 10) & 0x3FF) + 1, kEfbHeight);
    const Rect rect{x, y, right - x, bottom - y};

    const std::uint32_t stride = state.bp(kBpStride) << 5;
    if ((copy & kToXfb) && stride != 0) {
        if ((state.bp(kBpZControl) & 7) == kZ24) {
            throw GxError("EFB copy at " + hex32(at) + " to the XFB with the Z24 pixel format (a depth copy) is not modelled",
                          at);
        }
        const std::uint32_t y_scale_reg = state.bp(kBpYScale);
        float y_scale;
        if (copy & kScaleInvert) {
            if (y_scale_reg == 0) {
                throw GxError("EFB copy at " + hex32(at) + " with scale_invert and a y scale of 0 is not modelled", at);
            }
            y_scale = 256.0f / static_cast<float>(y_scale_reg);
        } else {
            y_scale = static_cast<float>(y_scale_reg) / 256.0f;
        }
        const float gamma = kGamma[(copy >> 7) & 3];
        std::uint32_t filter_sum = 0;
        for (const std::uint32_t w : filter_weights(state)) filter_sum += w;
        const std::uint32_t dest = state.bp(kBpDest) << 5;
        // Checked before the EFB is read, so an error leaves everything as it was.
        check_even(rect, dest);
        check_xfb_area(mem1.size(), dest, stride, xfb_copy_rows(rect.height, y_scale),
                       2 * static_cast<std::uint32_t>(rect.width));
        const auto rows = xfb_copy_rows(rect.height, y_scale);
        const auto bytes = std::size_t{rows - 1} * stride + 2u * static_cast<unsigned>(rect.width);
        writes.note(dest, bytes);
        const bool later = deferred && deferred->defer_xfb(rect, dest, stride, y_scale, gamma, filter_sum);
        if (deferred && !later) deferred->prepare_write(dest, bytes);
        if (!later && !backend.read_xfb(rect, mem1.subspan(dest), stride, y_scale, gamma, filter_sum)) {
            std::vector<std::uint32_t> pixels(static_cast<std::size_t>(rect.width) * static_cast<std::size_t>(rect.height));
            backend.read_color(rect, pixels);
            write_xfb_copy(mem1, dest, stride, rect, y_scale, pixels, gamma, filter_sum);
        }
    }
    if (!(copy & kToXfb) && stride != 0) copy_to_texture(state, backend, mem1, copy, rect, at, writes, deferred);
    if (copy & kClear) clear_screen(state, backend, rect);
}

}  // namespace ezy::gc::gx
