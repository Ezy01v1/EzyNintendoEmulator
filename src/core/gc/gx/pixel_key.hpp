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
//   texture: the TEV order's enable bit and at least one texgen; texmap then names the sampler.
//   texcoord: the TEV order's coordinate, always recorded, because the indirect wrap and
//     add-previous use it whether or not the stage samples (a coordinate not below numtexgens
//     reads coordinate 0, Dolphin's quirk).
//   ras: the TEV order's colour channel, 0 = colour 0, 1 = colour 1, 5 = bump alpha, 6 = bump
//     alpha normalized, 7 = zero. 2-4 are invalid: make_pixel_key throws for them.
//   indirect: BP 0x10 + n (21 bits, BPMemory.h TevStageIndirect): bt 0-1 (indirect stage), fmt
//     2-3, bias 4-6, bs 7-8 (bump alpha), matrix_index 9-10, matrix_id 11-12, sw 13-15,
//     tw 16-18, lb_utclod 19, fb_addprev 20. lb_utclod is accepted with no effect: as in
//     Dolphin, the LOD comes from the final coordinates.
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
    std::uint32_t indirect = 0;
    bool operator==(const TevStageKey&) const = default;
};

// An indirect stage some TEV stage in use reads (Dolphin's nIndirectStagesUsed): the texture
// map and coordinate BP 0x27 (IREF) gives it.
struct IndirectStageKey {
    bool used = false;
    std::uint8_t texmap = 0, texcoord = 0;
    bool operator==(const IndirectStageKey&) const = default;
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
    // BP 0x00 bits 16-18. indirect[i] for i < ind_stages: the stages a TEV stage in use reads
    // (`used`, with bs or matrix_index set), their coordinate reading 0 when not below texgens.
    std::uint8_t ind_stages = 0;
    std::array<IndirectStageKey, 4> indirect{};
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
    bool fog_range = false;  // BP 0xE8 bit 10: the fog's depth grows towards the sides of the screen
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
//   fog_range: with range adjustment, [0..10] = how much the eye distance grows 0, 32, ..., 320
//     pixels away from the centre column (1, then BP 0xE9-0xED's ten 4.8 values, which libogc's
//     GX_InitFogAdjTable computes as the distance to a point of the screen over its depth) and
//     [11] = that column (BP 0xE8 bits 0-9, less the usual 342). fog_float.w = the EFB's pixels
//     per drawn pixel, which the backend sets.
//   ind_scale: {ss0, ts0, ss1, ts1} of BP 0x25 (indirect stages 0, 1) and 0x26 (2, 3).
//   ind_matrix: rows 2k = {ma, mc, me, 17 - scale} and 2k + 1 = {mb, md, mf, 17 - scale} of
//     indirect matrix k (BP 0x06 + 3k, columns A, B, C; signed 11-bit entries; scale = bits
//     22-23 of A and B and bit 22 of C, PixelShaderManager's I_INDTEXMTX).
struct PixelConstants {
    std::array<std::array<std::int32_t, 4>, 4> colors{};
    std::array<std::array<std::int32_t, 4>, 4> konst{};
    std::array<std::int32_t, 4> alpha{};
    std::array<std::array<std::int32_t, 4>, 8> texdims{{{1, 1, 1, 1}, {1, 1, 1, 1}, {1, 1, 1, 1}, {1, 1, 1, 1},
                                                        {1, 1, 1, 1}, {1, 1, 1, 1}, {1, 1, 1, 1}, {1, 1, 1, 1}}};
    std::array<std::int32_t, 4> fog_color{};
    std::array<float, 4> fog_float{};
    std::array<std::int32_t, 4> fog_int{0, 1, 0, 1};
    std::array<std::array<std::int32_t, 4>, 2> ind_scale{};
    std::array<std::array<std::int32_t, 4>, 6> ind_matrix{};
    std::array<float, 12> fog_range{};
    bool operator==(const PixelConstants&) const = default;
};

// The key from the BP registers. Throws GxError (with the register) for what is not modelled
// or invalid: an indirect command (BP 0x10 + n, stage in use) with a matrix id but no matrix,
// matrix id 3 on an existing indirect stage, or a dynamic S/T matrix on an existing indirect
// stage whose TEV coordinate is not below numtexgens (Dolphin's ASSERTs in WriteStage), the invalid
// raster channels 2-4, z freeze (BP 0x00 bit 19), and EFB pixel formats other than RGB8_Z24, RGBA6_Z24 and RGB565_Z16 (BP 0x43;
// RGB565 draws as RGB8, as in Dolphin: its 5/6-bit rounding happens in the EFB copy).
[[nodiscard]] PixelShaderKey make_pixel_key(const State& state);
[[nodiscard]] PixelConstants pixel_constants(const State& state);

}  // namespace ezy::gc::gx

template <>
struct std::hash<ezy::gc::gx::PixelShaderKey> {
    std::size_t operator()(const ezy::gc::gx::PixelShaderKey& key) const noexcept { return key.hash(); }
};
