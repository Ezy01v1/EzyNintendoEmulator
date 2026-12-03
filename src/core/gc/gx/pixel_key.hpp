#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>

namespace ezy::gc::gx {

class State;

// The GX pixel pipeline as the host pixel shader needs it: the TEV stages, the alpha test, the
// EFB pixel format, dithering, fog and the logic op (design, "Piezas": clave del TEV). Sources:
// Dolphin master, VideoCommon/PixelShaderGen.cpp (GetPixelShaderUid, WriteStage,
// WriteTevRegular, WriteAlphaTest, WriteFog, WriteColor), BPMemory.h/.cpp, RenderState.cpp
// (BlendingState::Generate) and PixelShaderManager.cpp, read 2026-12-02.
//
// The key holds what changes the shader's code; the values the shader reads at run time (TEV
// colour registers, konst colours, alpha references, texture sizes, fog parameters) are in
// PixelConstants. As Dolphin's uid, a stage records its raster channel and swap only when a
// raster input is used, its konst selections only when konst is used, and its texture and swap
// only when it samples, so draws that differ only in what the shader does not read share a
// shader.

// One TEV stage.
//   color: BP 0xC0 + 2n (24 bits): d 0-3, c 4-7, b 8-11, a 12-15, bias 16-17 (3 = compare),
//     op 18 (or the comparison, GT/EQ), clamp 19, scale 20-21 (or the compare mode), dest 22-23.
//   alpha: BP 0xC1 + 2n with the swap selections (bits 0-3) cleared: d 4-6, c 7-9, b 10-12,
//     a 13-15, then as `color`.
//   texture: the TEV order's enable bit and at least one texgen; texmap and texcoord then name
//     the sampler and coordinate (a coordinate not below numtexgens reads coordinate 0, Dolphin's
//     quirk).
//   ras: the TEV order's colour channel, 0 = colour 0, 1 = colour 1, 7 = zero. Bump alpha (5,
//     6) needs indirect texturing and 2-4 are invalid: make_pixel_key throws for them.
//   konst_color/konst_alpha: KSEL selections (0-7 fractions of 255, 12-31 konst registers).
//   ras_swap/tex_swap: the swap table (KSEL pairs) as source channel per output r, g, b, a.
struct TevStageKey {
    std::uint32_t color = 0x08FFFA;  // d = raster colour, a = b = c = 0, clamped
    std::uint32_t alpha = 0x08FFD0;  // d = raster alpha, a = b = c = 0, clamped
    std::uint8_t texmap = 0, texcoord = 0;
    bool texture = false;
    std::uint8_t ras = 0;
    std::uint8_t konst_color = 0, konst_alpha = 0;
    std::array<std::uint8_t, 4> ras_swap{0, 1, 2, 3}, tex_swap{0, 1, 2, 3};
    bool operator==(const TevStageKey&) const = default;
};

// Dolphin's AlphaTest::TestResult: the alpha test's outcome when it does not depend on alpha.
enum class AlphaTestResult : std::uint8_t { Pass, Fail, Undetermined };
[[nodiscard]] AlphaTestResult alpha_test_result(std::uint32_t bp_alpha_compare);

// The whole pixel shader. The default draws colour 0 unchanged into an RGB8 EFB: one stage that
// passes the raster colour, no texgens, no alpha test, no fog.
struct PixelShaderKey {
    std::uint8_t stages = 1;   // BP 0x00 bits 10-13, plus one
    std::uint8_t texgens = 0;  // BP 0x00 bits 0-3
    std::array<TevStageKey, 16> stage{};  // stages past `stages` keep their defaults
    // BP 0xF3: written when the result is Undetermined, or Fail with late depth (Dolphin's
    // GetPixelShaderUid). `early_z` (BP 0x43 bit 6 with the depth test on) then makes the
    // shader run after the depth test and update ([earlydepthstencil]): a discarded pixel still
    // writes its depth, as on the console.
    bool alpha_test = false;
    std::uint8_t alpha_comp0 = 7, alpha_comp1 = 7, alpha_logic = 0;
    bool early_z = false;
    // BP 0x43 pixel format RGBA6_Z24: colour and alpha are written with 6 bits. `dither` is BP
    // 0x41 bit 2, which only applies to RGBA6 (Flipper's 2x2 Bayer matrix). `dst_alpha` is BP
    // 0x42's constant alpha (enabled, alpha updates on, RGBA6) replacing the written alpha.
    bool rgba6 = false, dither = false, dst_alpha = false;
    // BP 0xF1 bits 21-23 (0 off, 2 linear, 4-7 exponential) and bit 20 (orthographic).
    std::uint8_t fog = 0;
    bool fog_orthographic = false;
    // BP 0x41 logic op (bit 1, not with blending, and not NoOp, which only masks writes): the
    // shader writes integers for the output merger's logic op.
    bool logic_op = false;

    bool operator==(const PixelShaderKey&) const = default;
    [[nodiscard]] std::size_t hash() const noexcept;
};

// The values the pixel shader reads, in the layout of its constant buffer (16-byte rows).
//   colors: the TEV registers prev, c0, c1, c2 (BP 0xE0-0xE7 with bit 23 clear), RGBA, signed
//     11-bit; konst: K0-K3 (bit 23 set). A write sets the two channels it carries (RA or BG)
//     of the colour or the konst register its type bit names (BPStructs.cpp BPMEM_TEV_COLOR_*).
//   alpha: BP 0xF3 ref0, ref1; [3] BP 0x42's constant alpha.
//   texdims[i]: x, y the size of texture map i (BP 0x88), z, w the scale of texture coordinate
//     i (BP 0x30 + 2i, 0x31 + 2i, plus one): the shader turns coordinate i into a 1/128 fixed
//     point texel position, then into [0, 1] by the texture's size (Dolphin's sampleTexture).
//   fog_color: BP 0xF2 r, g, b. fog_float: x = A (BP 0xEE), y = C (BP 0xF1), as Dolphin's
//     FogParams::GetA/GetC (11-bit mantissa floats, the NaN case resolved). fog_int: y = B's
//     magnitude (BP 0xEF), w = its shift (BP 0xF0).
struct PixelConstants {
    std::array<std::array<std::int32_t, 4>, 4> colors{};
    std::array<std::array<std::int32_t, 4>, 4> konst{};
    std::array<std::int32_t, 4> alpha{};
    std::array<std::array<std::int32_t, 4>, 8> texdims{{{1, 1, 1, 1}, {1, 1, 1, 1}, {1, 1, 1, 1}, {1, 1, 1, 1},
                                                        {1, 1, 1, 1}, {1, 1, 1, 1}, {1, 1, 1, 1}, {1, 1, 1, 1}}};
    std::array<std::int32_t, 4> fog_color{};
    std::array<float, 4> fog_float{};
    std::array<std::int32_t, 4> fog_int{0, 1, 0, 1};
    bool operator==(const PixelConstants&) const = default;
};

// The key from the BP registers. Throws GxError (with the register) for what is not modelled:
// indirect texturing (BP 0x10 + n not zero for a stage in use, or bump alpha as the raster
// channel), the invalid raster channels 2-4, z freeze (BP 0x00 bit 19), fog range adjustment
// (BP 0xE8 bit 10), and EFB pixel formats other than RGB8_Z24, RGBA6_Z24 and RGB565_Z16 (BP 0x43;
// RGB565 draws as RGB8, as in Dolphin: its 5/6-bit rounding happens in the EFB copy).
[[nodiscard]] PixelShaderKey make_pixel_key(const State& state);
[[nodiscard]] PixelConstants pixel_constants(const State& state);

}  // namespace ezy::gc::gx

template <>
struct std::hash<ezy::gc::gx::PixelShaderKey> {
    std::size_t operator()(const ezy::gc::gx::PixelShaderKey& key) const noexcept { return key.hash(); }
};
