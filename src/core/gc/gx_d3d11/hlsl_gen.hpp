#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "gc/gx/pixel_key.hpp"

namespace ezy::gc::gx::d3d11 {

// HLSL (Shader Model 5) for the GX pixel pipeline of `key`, entry point `main`: Dolphin's
// PixelShaderGen (master, read 2026-12-02) for this backend. Inputs: SV_Position, COLOR0/1 (the
// two colour channels, [0, 1]) and TEXCOORD0-7 (s, t, q). Constant buffer b0 is PixelConstants
// (pixel_key.hpp) byte for byte; texture map i is t<i> with sampler s<i>.
//
// Per pixel, as WriteFragmentBody and GeneratePixelShaderCode:
// - Texture coordinate i becomes a 1/128-texel fixed point position: (s, t) / q (q = 0: s, t)
//   times the coordinate's scale * 128, truncated; a stage samples map m at that position
//   divided by m's size * 128 (wrap, filter and LOD from the sampler) and rounds to 8 bits,
//   then swaps channels. A stage that does not sample reads texture 255, or 0 without texgens.
// - Raster colour: round(channel * 255), swapped; konst from KSEL's fractions or K0-K3.
// - Each stage: inputs a, b, c masked to 8 bits, d signed; regular stages
//   ((d + bias) << s) +/- ((((a << 8) + (b - a) * (c + (c >> 7))) << s) + rb) >> 8, with
//   s = 1/2 for scale 2/4, rb = 128 (add) or 127 (subtract) and no rounding with divide by 2
//   (then >> 1); compare stages d + (a OP b ? c : 0) in R8, GR16, BGR24 or per channel
//   (RGB8, alpha: A8); clamped to 0..255 or -1024..1023 into prev or c0-c2.
// - The last stage's destination is the result, & 255. Then the alpha test (discard), the
//   alpha-of-1 quirk (blends as 0), dithering on RGBA6, fog, and the output: 8 bits (RGB8) or
//   6 bits (RGBA6; alpha always 6-bit, or BP 0x42's constant), with the 8-bit alpha in
//   SV_Target1 for dual-source blending; with a logic op the integer colour as uint4.
// - Fog uses the pixel's 24-bit depth, round(SV_Position.z * (2^24 - 1)) (the D24 value: this
//   backend stores depth / (2^24 - 1); Dolphin truncates * 2^24 of its own convention).
[[nodiscard]] std::string generate_pixel_shader(const PixelShaderKey& key);

// The same pipeline for any key, read at run time from constant buffer b1 (GeneralConstants): slower
// on the graphics card, but there is only one per GeneralVariant, so a key seen for the first time
// can be drawn at once while its own shader is compiled. The pixels are the same.
struct GeneralVariant {
    bool logic_op = false, early_z = false;  // what HLSL fixes in the declarations
};
[[nodiscard]] constexpr GeneralVariant general_variant(const PixelShaderKey& key) {
    return {key.logic_op, key.alpha_test && key.early_z};
}
[[nodiscard]] std::string generate_general_shader(GeneralVariant variant);

// What the general shader reads, worked out here as far as it can be: a table looked up for each
// pixel costs a graphics card many times what the arithmetic does.
//   general: stages, texgens, fog, 1 with a texture for the stages that do not sample (no texgens: 0).
//   alpha: the tests (bits: less, equal, greater), their logic, 1 to test.
//   flags: rgba6 (1), dither (2), constant alpha (4), orthographic fog (8), fog range (16).
//   Stage, each vector with the colour combiner in xyz and the alpha one in w:
//     inputs: a, b, c, d as 4 bits each of colour (0-15) and then of alpha (16-31) selections.
//     what: the raster channel (0-3; 5 and 6 the bumps, 7 zero), the texture map (8 = none), its
//       coordinate, and the destinations (colour in bits 0-1, alpha 2-3).
//     swaps: the source channel of r, g, b, a, 2 bits each: raster, then texture from bit 8.
//     konst; offset (the bias), left, round, negate (-1 to subtract), right; low, high (the clamp).
//     compare: x 1 if the colour compares, y the alpha, z 1 + the colour's mode or'd with 8 for ==,
//       w the alpha's.
//     indirect: map (8 = none), coordinate, wrap masks for s and t.
//     bump: the texel's field (0-2, 3 = keep the last), its shift, the format's shift, and bits: 1 to
//       add to the last stage's coordinate, 2 if this one's is of any use.
//     matrix: 0 none, 1 + 2 * index of a static one's rows, 8 S, 9 T; the bias for each field in yzw.
//     shift: of the offset, right (negative: left), and of the indirect coordinate, s and t.
struct GeneralConstants {
    using Row = std::array<std::int32_t, 4>;
    struct Stage {
        std::array<std::uint32_t, 4> inputs{}, what{};
        Row swaps{}, konst{}, offset{}, left{}, round{}, negate{}, right{}, low{}, high{}, compare{}, indirect{}, bump{},
            matrix{}, shift{};
    };
    std::array<std::uint32_t, 4> general{}, alpha{}, flags{};
    std::array<Stage, 16> stage{};
};
[[nodiscard]] GeneralConstants general_constants(const PixelShaderKey& key, const PixelConstants& constants);

// Compiles HLSL for ps_5_0 (entry `main`) with D3DCompile and returns the bytecode; a failure
// throws BackendError with the compiler's messages.
[[nodiscard]] std::vector<std::uint8_t> compile_pixel_shader(std::string_view hlsl);

}  // namespace ezy::gc::gx::d3d11
