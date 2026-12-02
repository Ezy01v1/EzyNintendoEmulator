#pragma once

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

// Compiles HLSL for ps_5_0 (entry `main`) with D3DCompile and returns the bytecode; a failure
// throws BackendError with the compiler's messages.
[[nodiscard]] std::vector<std::uint8_t> compile_pixel_shader(std::string_view hlsl);

}  // namespace ezy::gc::gx::d3d11
