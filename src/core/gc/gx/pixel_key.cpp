#include "gc/gx/pixel_key.hpp"

#include <bit>
#include <limits>
#include <string>

#include "gc/gx/gx_state.hpp"

namespace ezy::gc::gx {

namespace {

constexpr std::uint8_t kBpGenMode = 0x00, kBpIndMtx = 0x06, kBpIndCmd = 0x10, kBpRas1Ss0 = 0x25, kBpIref = 0x27, kBpZMode = 0x40, kBpBlendMode = 0x41,
                       kBpConstantAlpha = 0x42, kBpZControl = 0x43, kBpTevColorEnv = 0xC0, kBpFogRange = 0xE8,
                       kBpFogA = 0xEE, kBpFogBMagnitude = 0xEF, kBpFogBShift = 0xF0, kBpFogC = 0xF1,
                       kBpFogColor = 0xF2, kBpAlphaCompare = 0xF3, kBpTevKSel = 0xF6;
constexpr unsigned kNever = 0, kAlways = 7;
// TevColorArg / TevAlphaArg: the raster and konst inputs.
constexpr unsigned kCRasColor = 10, kCRasAlpha = 11, kCKonst = 14;
constexpr unsigned kARasAlpha = 5, kAKonst = 6;

std::string hex(std::uint32_t value) {
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string s = "0x";
    for (int shift = 4; shift >= 0; shift -= 4) s += digits[value >> shift & 15];
    return s;
}

// The swap table `id`: KSEL 2 * id gives r and g, 2 * id + 1 gives b and a (GetSwapTable).
std::array<std::uint8_t, 4> swap_table(const State& state, unsigned id) {
    const std::uint32_t rg = state.bp(static_cast<std::uint8_t>(kBpTevKSel + 2 * id));
    const std::uint32_t ba = state.bp(static_cast<std::uint8_t>(kBpTevKSel + 2 * id + 1));
    return {static_cast<std::uint8_t>(rg & 3), static_cast<std::uint8_t>(rg >> 2 & 3), static_cast<std::uint8_t>(ba & 3),
            static_cast<std::uint8_t>(ba >> 2 & 3)};
}

// FogParam0/FogParam3::FloatValue: sign, 8-bit exponent and 11-bit mantissa.
float fog_float(std::uint32_t v) {
    return std::bit_cast<float>((v >> 19 & 1) << 31 | (v >> 11 & 0xFF) << 23 | (v & 0x7FF) << 12);
}

}  // namespace

AlphaTestResult alpha_test_result(std::uint32_t reg) {
    const unsigned comp0 = reg >> 16 & 7, comp1 = reg >> 19 & 7;
    const bool always0 = comp0 == kAlways, always1 = comp1 == kAlways;
    const bool never0 = comp0 == kNever, never1 = comp1 == kNever;
    switch (reg >> 22 & 3) {
        case 0:  // AND
            if (always0 && always1) return AlphaTestResult::Pass;
            if (never0 || never1) return AlphaTestResult::Fail;
            break;
        case 1:  // OR
            if (always0 || always1) return AlphaTestResult::Pass;
            if (never0 && never1) return AlphaTestResult::Fail;
            break;
        case 2:  // XOR
            if ((always0 && never1) || (never0 && always1)) return AlphaTestResult::Pass;
            if ((always0 && always1) || (never0 && never1)) return AlphaTestResult::Fail;
            break;
        default:  // XNOR
            if ((always0 && never1) || (never0 && always1)) return AlphaTestResult::Fail;
            if ((always0 && always1) || (never0 && never1)) return AlphaTestResult::Pass;
            break;
    }
    return AlphaTestResult::Undetermined;
}

std::size_t PixelShaderKey::hash() const noexcept {
    std::uint64_t h = 14695981039346656037ull;
    const auto mix = [&h](std::uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    mix(stages), mix(texgens);
    for (unsigned i = 0; i < stages && i < stage.size(); ++i) {
        const TevStageKey& s = stage[i];
        mix(s.color), mix(s.alpha);
        mix(std::uint64_t{s.texmap} | std::uint64_t{s.texcoord} << 8 | std::uint64_t{s.texture} << 16 |
            std::uint64_t{s.ras} << 24 | std::uint64_t{s.konst_color} << 32 | std::uint64_t{s.konst_alpha} << 40);
        mix(std::bit_cast<std::uint32_t>(s.ras_swap) | std::uint64_t{std::bit_cast<std::uint32_t>(s.tex_swap)} << 32);
        mix(s.indirect);
    }
    mix(ind_stages);
    for (unsigned i = 0; i < ind_stages && i < indirect.size(); ++i) {
        mix(std::uint64_t{indirect[i].used} | std::uint64_t{indirect[i].texmap} << 8 |
            std::uint64_t{indirect[i].texcoord} << 16);
    }
    mix(std::uint64_t{alpha_test} | std::uint64_t{alpha_comp0} << 8 | std::uint64_t{alpha_comp1} << 16 |
        std::uint64_t{alpha_logic} << 24 | std::uint64_t{early_z} << 32 | std::uint64_t{rgba6} << 40 |
        std::uint64_t{dither} << 48 | std::uint64_t{dst_alpha} << 56);
    mix(std::uint64_t{fog} | std::uint64_t{fog_orthographic} << 8 | std::uint64_t{logic_op} << 16 |
        std::uint64_t{fog_range} << 24);
    return static_cast<std::size_t>(h);
}

PixelShaderKey make_pixel_key(const State& state) {
    PixelShaderKey key;
    const std::uint32_t genmode = state.bp(kBpGenMode);
    if ((genmode >> 19 & 1) != 0) throw GxError("BP 0x00: z freeze is not implemented", kBpGenMode);
    key.texgens = static_cast<std::uint8_t>(genmode & 15);
    key.stages = static_cast<std::uint8_t>((genmode >> 10 & 15) + 1);
    key.ind_stages = static_cast<std::uint8_t>(genmode >> 16 & 7);

    unsigned indirect_used = 0;  // GetPixelShaderUid's nIndirectStagesUsed
    for (unsigned n = 0; n < key.stages; ++n) {
        TevStageKey& s = key.stage[n];
        s = TevStageKey{};
        const auto ind = static_cast<std::uint8_t>(kBpIndCmd + n);
        s.indirect = state.bp(ind) & 0x1FFFFF;
        const unsigned bt = s.indirect & 3, bs = s.indirect >> 7 & 3;
        const unsigned matrix_index = s.indirect >> 9 & 3, matrix_id = s.indirect >> 11 & 3;
        const std::uint32_t order = state.tev_order(n);
        // WriteStage's ASSERTs: matrix_id must be Indirect (0) with matrix_index Off, S, T or
        // Indirect (0-2) when an existing indirect stage applies a matrix, and the dynamic S/T
        // matrices need the stage's texture coordinate (has_tex_coord).
        if (matrix_index == 0 && matrix_id != 0) {
            throw GxError("BP " + hex(ind) + ": indirect matrix id " + std::to_string(matrix_id) +
                              " without a matrix (TEV stage " + std::to_string(n) + ") is invalid",
                          ind);
        }
        if (bt < key.ind_stages && matrix_index != 0 && matrix_id == 3) {
            throw GxError("BP " + hex(ind) + ": indirect matrix id 3 (TEV stage " + std::to_string(n) + ") is invalid", ind);
        }
        if (bt < key.ind_stages && matrix_index != 0 && matrix_id != 0 && (order >> 3 & 7) >= key.texgens) {
            throw GxError("BP " + hex(ind) + ": dynamic indirect matrix (TEV stage " + std::to_string(n) +
                              ") without a texture coordinate is invalid",
                          ind);
        }
        if (bs != 0 || matrix_index != 0) indirect_used |= 1u << bt;  // TevStageIndirect::IsActive
        const std::uint32_t cc = state.bp(static_cast<std::uint8_t>(kBpTevColorEnv + 2 * n)) & 0xFFFFFF;
        const std::uint32_t ac = state.bp(static_cast<std::uint8_t>(kBpTevColorEnv + 2 * n + 1)) & 0xFFFFFF;
        s.color = cc;
        s.alpha = ac & 0xFFFFF0;

        const auto color_uses = [cc](unsigned arg) {
            return (cc >> 12 & 15) == arg || (cc >> 8 & 15) == arg || (cc >> 4 & 15) == arg || (cc & 15) == arg;
        };
        const auto alpha_uses = [ac](unsigned arg) {
            return (ac >> 13 & 7) == arg || (ac >> 10 & 7) == arg || (ac >> 7 & 7) == arg || (ac >> 4 & 7) == arg;
        };
        if (color_uses(kCRasColor) || color_uses(kCRasAlpha) || alpha_uses(kARasAlpha)) {
            const unsigned channel = order >> 7 & 7;
            if (channel >= 2 && channel <= 4) {
                throw GxError("TEV stage " + std::to_string(n) + " reads raster channel " + std::to_string(channel) +
                                  ", which is invalid",
                              static_cast<std::uint32_t>(0x28 + n / 2));
            }
            s.ras = static_cast<std::uint8_t>(channel);
            s.ras_swap = swap_table(state, ac & 3);
        }
        const unsigned coordinate = order >> 3 & 7;
        s.texcoord = static_cast<std::uint8_t>(coordinate < key.texgens ? coordinate : 0);
        if ((order & 0x40) != 0 && key.texgens != 0) {
            s.texture = true;
            s.texmap = static_cast<std::uint8_t>(order & 7);
            s.tex_swap = swap_table(state, ac >> 2 & 3);
        }
        if (color_uses(kCKonst) || alpha_uses(kAKonst)) {
            const std::uint32_t ksel = state.bp(static_cast<std::uint8_t>(kBpTevKSel + n / 2));
            s.konst_color = static_cast<std::uint8_t>(ksel >> ((n & 1) != 0 ? 14 : 4) & 31);
            s.konst_alpha = static_cast<std::uint8_t>(ksel >> ((n & 1) != 0 ? 19 : 9) & 31);
        }
    }
    const std::uint32_t iref = state.bp(kBpIref);
    for (unsigned i = 0; i < key.ind_stages && i < key.indirect.size(); ++i) {
        if ((indirect_used >> i & 1) == 0) continue;
        const unsigned coordinate = iref >> (6 * i + 3) & 7;
        key.indirect[i] = {true, static_cast<std::uint8_t>(iref >> (6 * i) & 7),
                           static_cast<std::uint8_t>(coordinate < key.texgens ? coordinate : 0)};
    }

    const std::uint32_t zcontrol = state.bp(kBpZControl);
    const unsigned format = zcontrol & 7;
    if (format > 2) {
        throw GxError("BP 0x43: drawing into the EFB pixel format " + std::to_string(format) + " is not implemented",
                      kBpZControl);
    }
    const bool depth_test = (state.bp(kBpZMode) & 1) != 0;
    const bool early_z = depth_test && (zcontrol & 0x40) != 0;
    const bool late_z = depth_test && !early_z;
    const std::uint32_t alpha = state.bp(kBpAlphaCompare);
    const AlphaTestResult result = alpha_test_result(alpha);
    if (result == AlphaTestResult::Undetermined || (result == AlphaTestResult::Fail && late_z)) {
        key.alpha_test = true;
        key.alpha_comp0 = static_cast<std::uint8_t>(alpha >> 16 & 7);
        key.alpha_comp1 = static_cast<std::uint8_t>(alpha >> 19 & 7);
        key.alpha_logic = static_cast<std::uint8_t>(alpha >> 22 & 3);
        key.early_z = early_z;
    }

    const std::uint32_t blend = state.bp(kBpBlendMode);
    key.rgba6 = format == 1;
    key.dither = key.rgba6 && (blend >> 2 & 1) != 0;
    key.dst_alpha = key.rgba6 && (state.bp(kBpConstantAlpha) >> 8 & 1) != 0 && (blend >> 4 & 1) != 0;
    // BlendMode::UseLogicOp: logic ops apply without blending; NoOp (5) only masks writes.
    key.logic_op = (blend & 1) == 0 && (blend >> 1 & 1) != 0 && (blend >> 12 & 15) != 5;

    const std::uint32_t fog = state.bp(kBpFogC);
    key.fog = static_cast<std::uint8_t>(fog >> 21 & 7);
    if (key.fog != 0) {
        if (key.fog == 1 || key.fog == 3) {
            throw GxError("BP 0xF1: fog type " + std::to_string(key.fog) + " is undefined", kBpFogC);
        }
        key.fog_range = (state.bp(kBpFogRange) >> 10 & 1) != 0;
        key.fog_orthographic = (fog >> 20 & 1) != 0;
    }
    return key;
}

PixelConstants pixel_constants(const State& state) {
    PixelConstants k;
    k.colors = state.tev_colors();
    k.konst = state.tev_konst();
    const std::uint32_t alpha = state.bp(kBpAlphaCompare);
    k.alpha = {static_cast<std::int32_t>(alpha & 0xFF), static_cast<std::int32_t>(alpha >> 8 & 0xFF), 0,
               static_cast<std::int32_t>(state.bp(kBpConstantAlpha) & 0xFF)};
    for (unsigned i = 0; i < 8; ++i) {
        const std::uint32_t image = state.texture_register(0x88, i);
        const auto scale = [&](unsigned reg) {
            return static_cast<std::int32_t>((state.bp(static_cast<std::uint8_t>(reg)) & 0xFFFF) + 1);
        };
        k.texdims[i] = {static_cast<std::int32_t>((image & 0x3FF) + 1), static_cast<std::int32_t>((image >> 10 & 0x3FF) + 1),
                        scale(0x30 + 2 * i), scale(0x31 + 2 * i)};
    }
    const std::uint32_t color = state.bp(kBpFogColor);
    k.fog_color = {static_cast<std::int32_t>(color >> 16 & 0xFF), static_cast<std::int32_t>(color >> 8 & 0xFF),
                   static_cast<std::int32_t>(color & 0xFF), 0};
    const std::uint32_t a = state.bp(kBpFogA), c = state.bp(kBpFogC);
    // FogParams::IsNaNCase: both exponents 255 give A = 0 and C = -inf, or +inf if either is
    // negative (BPMemory.cpp).
    if ((a >> 11 & 0xFF) == 0xFF && (c >> 11 & 0xFF) == 0xFF) {
        constexpr float inf = std::numeric_limits<float>::infinity();
        k.fog_float = {0.0f, ((a >> 19 & 1) == 0 && (c >> 19 & 1) == 0) ? -inf : inf, 0, 0};
    } else {
        k.fog_float = {fog_float(a), fog_float(c), 0, 0};
    }
    k.fog_int = {0, static_cast<std::int32_t>(state.bp(kBpFogBMagnitude) & 0xFFFFFF), 0,
                 static_cast<std::int32_t>(state.bp(kBpFogBShift) & 0xFFFFFF)};
    const std::uint32_t range = state.bp(kBpFogRange);
    if ((range >> 10 & 1) != 0) {
        k.fog_range[0] = 1.0f;
        for (unsigned i = 0; i < 5; ++i) {
            const std::uint32_t pair = state.bp(static_cast<std::uint8_t>(kBpFogRange + 1 + i));
            k.fog_range[1 + 2 * i] = static_cast<float>(pair & 0xFFF) / 256.0f;
            k.fog_range[2 + 2 * i] = static_cast<float>(pair >> 12 & 0xFFF) / 256.0f;
        }
        k.fog_range[11] = static_cast<float>(static_cast<int>(range & 0x3FF) - 342);
    }
    for (unsigned i = 0; i < 2; ++i) {
        const std::uint32_t ss = state.bp(static_cast<std::uint8_t>(kBpRas1Ss0 + i));
        k.ind_scale[i] = {static_cast<std::int32_t>(ss & 15), static_cast<std::int32_t>(ss >> 4 & 15),
                          static_cast<std::int32_t>(ss >> 8 & 15), static_cast<std::int32_t>(ss >> 12 & 15)};
    }
    const auto s11 = [](std::uint32_t v) { return static_cast<std::int32_t>(v << 21) >> 21; };
    for (unsigned m = 0; m < 3; ++m) {
        const std::uint32_t col_a = state.bp(static_cast<std::uint8_t>(kBpIndMtx + 3 * m));
        const std::uint32_t col_b = state.bp(static_cast<std::uint8_t>(kBpIndMtx + 3 * m + 1));
        const std::uint32_t col_c = state.bp(static_cast<std::uint8_t>(kBpIndMtx + 3 * m + 2));
        // IND_MTXC keeps only bit 22 of the scale: the SDK writes bit 23, which the hardware ignores.
        const auto shift = static_cast<std::int32_t>(17 - ((col_a >> 22 & 3) | (col_b >> 22 & 3) << 2 | (col_c >> 22 & 1) << 4));
        k.ind_matrix[2 * m] = {s11(col_a & 0x7FF), s11(col_b & 0x7FF), s11(col_c & 0x7FF), shift};
        k.ind_matrix[2 * m + 1] = {s11(col_a >> 11 & 0x7FF), s11(col_b >> 11 & 0x7FF), s11(col_c >> 11 & 0x7FF), shift};
    }
    return k;
}

}  // namespace ezy::gc::gx
