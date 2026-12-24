#pragma once

#include <array>
#include <cstdint>
#include <span>

#include "gc/gx/backend.hpp"
#include "gc/mem1_writes.hpp"

namespace ezy::gc::gx {

class State;
class DeferredCopies;

// The rows an XFB copy of a `src_height`-row rectangle writes: Dolphin's num_xfb_lines,
// 1 + (height - 1) * y_scale in float, truncated (BPStructs.cpp, BPMEM_TRIGGER_EFB_COPY).
[[nodiscard]] std::uint32_t xfb_copy_rows(int src_height, float y_scale);

// Exact copy filter and gamma lookup shared by the CPU and packed GPU encoder.
std::array<std::uint32_t, 256> xfb_levels(float gamma, std::uint32_t filter_sum);
int xfb_source_row(std::uint32_t row, float y_scale, int height);

// Writes the EFB pixels `rgba` (src.width x src.height, 0xAABBGGRR, rows top first) to the XFB
// in MEM1 at `dest`, a row every `stride_bytes`, as YUV 4:2:2: four bytes Y0 U Y1 V per pair of
// pixels. xfb_copy_rows(src.height, y_scale) rows of 2 * src.width bytes; nothing else in MEM1
// changes. src.x/src.y are not read (rgba is already the rectangle).
//
// This is Dolphin's EFB-to-RAM XFB encoder (TextureConversionShader.cpp, master, read
// 2026-11-28: WriteSwizzler, WriteSampleFunction, WriteXFBEncoder), done on the CPU:
//   - Output row r reads source row floor((r + 0.5) / y_scale), clamped to the rectangle
//     (WriteSwizzler's uv0.y). Deviation: Dolphin adds the rectangle's top before dividing by
//     y_scale, so a copy whose top is not 0 and whose y_scale is not 1 reads other rows there;
//     here the rows are always the rectangle's own.
//   - Each pair reads pixels 2i (color0) and 2i + 1 (color1) of that row.
//   - The vertical copy filter. Deviation from Dolphin's EFB-to-RAM encoder, which uses
//     GetRAMCopyFilterCoefficients: the row above weighs coefficients 0 + 1, the row itself
//     2 + 3 + 4, the row below 5 + 6, shifted right by 6. Here all of `filter_sum` (the sum of
//     the seven BP 0x53/0x54 coefficients) weighs the row itself, as Dolphin's XFB-to-texture
//     path does with "disable copy filter" ({0, sum, 0}, GetVRAMCopyFilterCoefficients). It
//     is identical for the SDK's non-antialiased filter (0, 0, 21, 22, 21, 0, 0) and gives
//     less blur than the hardware for the deflicker modes; the brightness a game sets through
//     the coefficients is kept. Per channel: min((c * sum) >> 6 & 0x1FF, 255); alpha
//     untouched.
//   - Gamma: round(pow(c / 255, 1 / gamma) * 255) per RGB channel.
//   - YUV with the hardware constants, colours as c / 255:
//       Y = round(66 r + 129 g + 25 b + 16), U = round(-38 r - 74 g + 112 b + 128),
//       V = round(112 r - 94 g - 18 b + 128), U and V from the average of the pair;
//     each written as round-to-nearest-even(value * 255 / 256) (the encoder's value / 256 in a
//     BGRA8 target, so the bytes are Y0 U Y1 V).
// A rectangle of odd width throws GxError (a pair needs two pixels; the XFB is always even);
// so does an area outside MEM1, with its address, before anything is written.
void write_xfb_copy(std::span<std::uint8_t> mem1, std::uint32_t dest, std::uint32_t stride_bytes, Rect src,
                    float y_scale, std::span<const std::uint32_t> rgba, float gamma = 1.0f,
                    std::uint32_t filter_sum = 64);

// BP 0x52, the EFB copy (UPE_Copy, `copy` the stored value), as BPStructs.cpp runs it, with
// the copy registers of `state`. `at` is the command's address, for errors.
//   Source rectangle: BP 0x49 (x bits 0-9, y 10-19) and 0x4A (width - 1, height - 1), clamped to
//   the EFB. Origin outside the EFB: nothing at all happens (Dolphin copies nothing).
//   To the XFB (bit 14): the rectangle is read through backend.read_color and written by
//   write_xfb_copy to 0x4B << 5, stride 0x4D << 5 (0: nothing is written, Dolphin copies only
//   with a stride), y scale 0x4E / 256, or 256 / 0x4E with scale_invert (bit 10; 0x4E = 0 then
//   throws), gamma bits 7-8 (1.0, 1.7, 2.2, and 2.2 for 3: Dolphin's s_gammaLUT), filter sum of the
//   seven 6-bit coefficients in 0x53 (bits 0-23) and 0x54 (bits 0-17; registers never set give
//   0, black, as the hardware). Rows: xfb_copy_rows of the clamped rectangle's height.
//   Deviation: Dolphin uses 0x4A's height unclamped; they differ only for a copy that runs past
//   the EFB's bottom. The odd-width and MEM1 checks run before the EFB is read. Not read for XFB copies, as Dolphin's XFB path:
//   clamp_top/bottom (bits 0-1: no row outside the rectangle is read here), the pixel format
//   (3-6), half_scale (9), frame_to_field (12-13), intensity (15), auto_conv (16): accepted, no
//   effect, as Dolphin master (BPStructs.cpp reads none of them for an XFB copy; frame_to_field,
//   the interlaced field copy, is read nowhere: games run with every row copied). An XFB copy
//   while the pixel format (0x43 bits 0-2) is Z24 (a depth copy) throws: not modelled.
//   To a texture (bit 14 clear) with a stride (0x4D << 5; 0: nothing is written): the
//   rectangle is sampled and encoded to 0x4B << 5 as efb_encode.hpp describes, with the format
//   of bits 3-6, the EFB's pixel format (Z24: from the depth buffer through read_depth, else
//   the colour through read_color; formats above Z24 throw), intensity (bits 15 and 16 both
//   set), half_scale (9), gamma (7-8), clamp_top/bottom (0-1) and the three sums of the copy
//   filter (w0 + w1, w2 + w3 + w4, w5 + w6). Not read for texture copies, as Dolphin's path:
//   scale_invert (10), frame_to_field (12-13), the y scale (accepted, no effect, as Dolphin
//   master). The texture cache sees the new
//   bytes through its content hash.
//   Clear (bit 11), after the copy, to the XFB or to a texture: Dolphin's ClearScreen on the
//   rectangle: colour if BP 0x41 bit 3 (color_update), alpha if 0x41 bit 4 (alpha_update) and
//   the pixel format (0x43 bits 0-2) has alpha (not RGB8_Z24, RGB565_Z16, Z24), depth if 0x40
//   bit 4 (update_enable); none: no clear. Colour 0x4F (alpha 8-15, red 0-7) / 0x50 (green
//   8-15, blue 0-7), depth 0x51. RGBA6_Z24 drops each channel to 6 bits (c6 << 2 | c6 >> 4);
//   RGB565_Z16 the colour to 5-6-5 bits (r5 << 3 | r5 >> 2, ...) and the depth to 16
//   (z16 << 8 | z16 >> 8): Dolphin's RGBA8ToRGBA6ToRGBA8, RGBA8ToRGB565ToRGBA8 and
//   Z24ToZ16ToZ24 (VideoCommon/VideoCommon.h, master; BPFunctions.cpp's ClearScreen calls
//   them).
// With `deferred`, a copy the backend can keep on the GPU reaches MEM1 when something reads or
// writes its pages (deferred_copies.hpp). Every reader sees the same bytes as without it.
void efb_copy(const State& state, Backend& backend, std::span<std::uint8_t> mem1, std::uint32_t copy,
              std::uint32_t at, Mem1Writes writes = {}, DeferredCopies* deferred = nullptr);

}  // namespace ezy::gc::gx
