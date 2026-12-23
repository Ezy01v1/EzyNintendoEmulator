#include "gc/gx/draw_state.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace ezy::gc::gx {

namespace {

struct Range {
    int offset, start, end;  // [start, end) in EFB pixels
};

// BPFunctions.cpp ComputeScissorRanges.
std::vector<Range> ranges(int start, int end, int offset, int efb_dim) {
    std::vector<Range> r;
    for (int extra = -4096; extra <= 4096; extra += 1024) {
        const int off = offset + extra;
        const int s = std::clamp(start - off, 0, efb_dim);
        const int e = std::clamp(end - off + 1, 0, efb_dim);
        if (s < e) r.push_back({off, s, e});
    }
    return r;
}

// PixelShaderGen::WriteStage retains the last raw texture sample for Z texturing.
int last_tev_texture(const State& state) {
    int texture = -1;
    const std::uint32_t genmode = state.bp(0x00);
    if ((genmode & 0xF) == 0) return texture;
    const unsigned last_stage = genmode >> 10 & 0xF;
    for (unsigned stage = 0; stage <= last_stage; ++stage) {
        const auto order = state.tev_order(stage);
        if (order & 0x40) texture = static_cast<int>(order & 7);
    }
    return texture;
}

// Uniform RGB makes a U24 depth sample independent of coordinates and base-level filtering.
// RGBA8 tiles store the A/R pairs first, followed by the G/B pairs.
std::uint32_t uniform_rgb24(const State& state, int texture) {
    const auto reg = [&](unsigned base) { return state.texture_register(base, static_cast<unsigned>(texture)); };
    const std::uint32_t image = reg(0x88);
    const bool manually_cached = (reg(0x8C) & (1u << 21)) != 0;
    const bool mipmapped = (reg(0x80) & 0x60) != 0 && (reg(0x84) & 0xFF00) != 0;
    if ((image >> 20) != 6 || manually_cached || mipmapped) {
        throw GxError("BP 0xF5: Z texture needs a uniform RGBA8 base level in MEM1", 0xF5);
    }

    const unsigned width = (image & 0x3FF) + 1;
    const unsigned height = (image >> 10 & 0x3FF) + 1;
    const unsigned tiles_x = (width + 3) / 4;
    const std::size_t bytes = std::size_t{tiles_x} * ((height + 3) / 4) * 64;
    const std::size_t addr = std::size_t{reg(0x94)} << 5;
    const auto mem1 = state.mem1();
    if (addr + bytes > mem1.size()) {
        throw GxError("BP 0xF5: Z texture is outside MEM1", 0xF5);
    }
    const auto texels = mem1.subspan(addr, bytes);
    const auto rgb = [&](std::size_t at) {
        return std::uint32_t{texels[at + 1]} << 16 | std::uint32_t{texels[at + 32]} << 8 | texels[at + 33];
    };
    const auto first = rgb(0);
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            const std::size_t tile = std::size_t{y / 4} * tiles_x + x / 4;
            const std::size_t at = 64 * tile + 2 * (4 * (y % 4) + x % 4);
            if (rgb(at) != first) {
                throw GxError("BP 0xF5: varying depth from a Z texture is not implemented", 0xF5);
            }
        }
    }
    return first;
}

// RenderState.cpp RemoveDstAlphaUsage / RemoveDstColorUsage / RemoveSrcColorUsage. The source
// and destination factor enums share their numbers; `source` tells them apart.
BlendFactor without_dst_alpha(BlendFactor f) {
    if (f == BlendFactor::DstAlpha) return BlendFactor::One;
    if (f == BlendFactor::InvDstAlpha) return BlendFactor::Zero;
    return f;
}
BlendFactor alpha_factor(BlendFactor f, bool source) {
    if (f == BlendFactor::Color) return source ? BlendFactor::DstAlpha : BlendFactor::SrcAlpha;
    if (f == BlendFactor::InvColor) return source ? BlendFactor::InvDstAlpha : BlendFactor::InvSrcAlpha;
    return f;
}

// BlendingState::Generate.
BlendState blend_state(const State& state) {
    BlendState b;
    const std::uint32_t mode = state.bp(0x41);
    const bool target_has_alpha = (state.bp(0x43) & 7) == 1;  // RGBA6_Z24
    const bool may_pass = alpha_test_result(state.bp(0xF3)) != AlphaTestResult::Fail;
    b.color_update = (mode >> 3 & 1) != 0 && may_pass;
    b.alpha_update = (mode >> 4 & 1) != 0 && target_has_alpha && may_pass;
    const bool dst_alpha = (state.bp(0x42) >> 8 & 1) != 0 && b.alpha_update;
    if ((mode & 1) != 0) {
        b.enable = true;
        if ((mode >> 11 & 1) != 0) {
            b.subtract = b.subtract_alpha = true;
            b.src = b.src_alpha = BlendFactor::One;
            b.dst = b.dst_alpha = BlendFactor::One;
            if (dst_alpha) {
                b.subtract_alpha = false;
                b.src_alpha = BlendFactor::One;
                b.dst_alpha = BlendFactor::Zero;
            }
        } else {
            b.src = static_cast<BlendFactor>(mode >> 8 & 7);
            b.dst = static_cast<BlendFactor>(mode >> 5 & 7);
            if (!target_has_alpha) {
                b.src = without_dst_alpha(b.src);
                b.dst = without_dst_alpha(b.dst);
            }
            b.src_alpha = alpha_factor(b.src, true);
            b.dst_alpha = alpha_factor(b.dst, false);
            if (dst_alpha) {
                b.src_alpha = BlendFactor::One;
                b.dst_alpha = BlendFactor::Zero;
            }
        }
    } else if ((mode >> 1 & 1) != 0) {
        b.logic_mode = static_cast<std::uint8_t>(mode >> 12 & 15);
        if (b.logic_mode == 5) {  // NoOp: Dolphin's fast path, writes only the constant alpha
            b.color_update = false;
            b.alpha_update = b.alpha_update && dst_alpha;
        } else {
            b.logic_op = true;
        }
    }
    if (!b.color_update) {
        b.src = BlendFactor::Zero;
        b.dst = BlendFactor::One;
    }
    if (!b.alpha_update) {
        b.src_alpha = BlendFactor::Zero;
        b.dst_alpha = BlendFactor::One;
    }
    return b;
}

}  // namespace

void stretch_depth(const DrawState& draw, std::span<ClipVertex> vertices) {
    if (draw.depth_scale == 1 && draw.depth_offset == 0) return;
    for (auto& v : vertices) v.pos[2] = draw.depth_scale * v.pos[2] + draw.depth_offset * v.pos[3];
}

LineStyle line_style(const State& state) {
    static constexpr std::array<float, 8> kGrowth = {0, 1.0f / 16, 1.0f / 8, 1.0f / 4, 1.0f / 2, 1, 1, 1};
    const std::uint32_t size = state.bp(0x22);
    LineStyle style;
    style.line.pixels = static_cast<float>(size & 0xFF) / 6.0f;
    style.point.pixels = static_cast<float>(size >> 8 & 0xFF) / 6.0f;
    style.line.texture = kGrowth[size >> 16 & 7];
    style.point.texture = kGrowth[size >> 19 & 7];
    for (unsigned i = 0; i < 8; ++i) {
        const std::uint32_t s = state.bp(static_cast<std::uint8_t>(0x30 + 2 * i));
        style.line.coordinates = static_cast<std::uint8_t>(style.line.coordinates | (s >> 18 & 1) << i);
        style.point.coordinates = static_cast<std::uint8_t>(style.point.coordinates | (s >> 19 & 1) << i);
    }
    const Viewport vp = state.viewport();
    style.width = std::max(1.0f, std::abs(2.0f * vp.wd));
    style.height = std::max(1.0f, std::abs(2.0f * vp.ht));
    return style;
}

DrawState draw_state(const State& state) {
    DrawState d;
    d.lines = line_style(state);
    const Viewport vp = state.viewport();

    // Scissor (ScissorResult and Best()).
    const std::uint32_t tl = state.bp(0x20), br = state.bp(0x21), off = state.bp(0x59);
    const int top = static_cast<int>(tl & 0x7FF), left = static_cast<int>(tl >> 12 & 0x7FF);
    const int bottom = static_cast<int>(br & 0x7FF), right = static_cast<int>(br >> 12 & 0x7FF);
    const int x_off = static_cast<int>(off & 0x1FF) << 1, y_off = static_cast<int>(off >> 10 & 0x1FF) << 1;
    // Scissor endpoints lie in the 11-bit register domain, including the final exclusive edge.
    // Clipping the viewport to this domain preserves all its intersections with those rectangles.
    if (!std::isfinite(vp.x_orig) || !std::isfinite(vp.y_orig) ||
        !std::isfinite(2.0f * vp.wd) || !std::isfinite(2.0f * vp.ht)) {
        throw GxError("XF viewport: non-finite origin or dimensions", 0x101A);
    }
    const auto edge = [](float value) { return static_cast<int>(std::clamp(value, 0.0f, 2048.0f)); };
    const int view_left = edge(vp.x_orig - std::abs(vp.wd));
    const int view_right = edge(vp.x_orig + std::abs(vp.wd));
    const int view_top = edge(vp.y_orig - std::abs(vp.ht));
    const int view_bottom = edge(vp.y_orig + std::abs(vp.ht));
    bool found = false;
    Range best_x{0, 0, 0}, best_y{0, 0, 0};
    int best_view_area = 0, best_area = 0;
    if (left <= right && top <= bottom) {
        for (const Range& rx : ranges(left, right, x_off, kEfbWidth)) {
            for (const Range& ry : ranges(top, bottom, y_off, kEfbHeight)) {
                const int x0 = std::clamp(rx.start + rx.offset, view_left, view_right);
                const int x1 = std::clamp(rx.end + rx.offset, view_left, view_right);
                const int y0 = std::clamp(ry.start + ry.offset, view_top, view_bottom);
                const int y1 = std::clamp(ry.end + ry.offset, view_top, view_bottom);
                const int view_area = (x1 - x0) * (y1 - y0);
                const int area = (rx.end - rx.start) * (ry.end - ry.start);
                if (!found || view_area > best_view_area || (view_area == best_view_area && area > best_area)) {
                    found = true;
                    best_x = rx, best_y = ry;
                    best_view_area = view_area, best_area = area;
                }
            }
        }
    }
    if (found) {
        d.scissor = Rect{best_x.start, best_y.start, best_x.end - best_x.start, best_y.end - best_y.start};
    } else {
        d.scissor = Rect{0, 0, 0, 0};  // Dolphin's bogus out-of-EFB rectangle: nothing drawn
    }

    // Viewport (SetScissorAndViewport).
    float x = (vp.x_orig - static_cast<float>(best_x.offset)) - vp.wd;
    float y = (vp.y_orig - static_cast<float>(best_y.offset)) + vp.ht;
    float width = 2.0f * vp.wd, height = -2.0f * vp.ht;
    if (width < 0) {
        x += width;
        width = -width;
    }
    if (height < 0) {
        y += height;
        height = -height;
    }
    d.viewport.x = x;
    d.viewport.y = y;
    d.viewport.width = width;
    d.viewport.height = height;
    // The depth range [farZ - zRange, farZ] (either order) over 2^24 - 1. The SDK's 2^24
    // (MKDD: zRange = farZ = 16777216) overshoots by one step: clamped, at most one 24-bit step
    // off near the end of the range. Anything wider is Dolphin's "oversized depth range",
    // which it computes in the vertex shader: not implemented.
    constexpr double kMaxDepth = 16777215.0;
    const double near_end = double{vp.far_z} - double{vp.z_range}, far_end = vp.far_z;
    const double lo = std::min(near_end, far_end), hi = std::max(near_end, far_end);
    if (!std::isfinite(lo) || !std::isfinite(hi)) {
        throw GxError("XF viewport: the depth range [" + std::to_string(lo) + ", " + std::to_string(hi) +
                          "] (zRange " + std::to_string(vp.z_range) + ", farZ " + std::to_string(vp.far_z) +
                          ") is not finite",
                      0x101C);
    }
    if (lo >= -1.0 && hi <= kMaxDepth + 1.0) {
        d.viewport.min_depth = static_cast<float>(std::clamp(lo / kMaxDepth, 0.0, 1.0));
        d.viewport.max_depth = static_cast<float>(std::clamp(hi / kMaxDepth, 0.0, 1.0));
    } else {
        d.viewport.min_depth = 0.0f;
        d.viewport.max_depth = 1.0f;
        d.depth_scale = static_cast<float>((hi - lo) / kMaxDepth);
        d.depth_offset = static_cast<float>(lo / kMaxDepth);
    }

    // ZMODE.
    const std::uint32_t zmode = state.bp(0x40);
    d.depth.enable = (zmode & 1) != 0;
    d.depth.func = static_cast<CompareFunc>(zmode >> 1 & 7);
    d.depth.update = d.depth.enable && (zmode >> 4 & 1) != 0;

    // PixelShaderGen: a late depth test uses the replacement sample plus the 24-bit bias.
    // A constant result can use a zero-width depth range without changing clip coordinates.
    const std::uint32_t ztex = state.bp(0xF5);
    const std::uint32_t ztex_op = ztex >> 2 & 3;
    const bool early_z = (state.bp(0x43) & 0x40) != 0;
    if (d.depth.enable && !early_z && ztex_op != 0) {
        if (ztex_op != 2 || (ztex & 3) != 2) {
            throw GxError("BP 0xF5: only U24 replacement Z textures are implemented", 0xF5);
        }
        const int texture = last_tev_texture(state);
        const auto sample = texture < 0 ? 0u : uniform_rgb24(state, texture);
        const auto z = (sample + state.bp(0xF4)) & 0xFFFFFF;
        const auto depth = static_cast<float>(static_cast<double>(z) / kMaxDepth);
        d.viewport.min_depth = d.viewport.max_depth = depth;
    }

    d.pixel = make_pixel_key(state);
    d.constants = pixel_constants(state);
    d.blend = blend_state(state);
    d.efb_format = static_cast<EfbFormat>(state.bp(0x43) & 7);
    return d;
}

CullMode cull_mode(const State& state) {
    auto mode = static_cast<CullMode>(state.bp(0x00) >> 14 & 3);
    if (state.viewport().wd < 0) {
        if (mode == CullMode::Back) mode = CullMode::Front;
        else if (mode == CullMode::Front) mode = CullMode::Back;
    }
    return mode;
}

}  // namespace ezy::gc::gx
