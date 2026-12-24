#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "gc/gx/backend.hpp"
#include "gc/mem1_writes.hpp"
#include "gc/gx/texture_decode.hpp"

namespace ezy::gc::gx {

// EFB copies to textures (BP 0x52 with copy_to_xfb clear), done on the CPU as Dolphin's
// EFB-to-RAM encoder does them on the GPU (master, read 2026-12-02:
// TextureConversionShader.cpp WriteSampleFunction, WriteSwizzler and the encoders;
// TextureCacheBase.cpp ResolveFramebufferCopyData, GetRAMCopyFilterCoefficients and CopyEFB;
// BPStructs.cpp BPMEM_TRIGGER_EFB_COPY).

// The copy formats (Dolphin's EFBCopyFormat), from UPE_Copy bits 3-6 as tp_realFormat:
// fmt / 2 + (fmt & 1) * 8. Depth copies use the same values (R4 = Z4, R8 = Z8H, G8 = Z8M,
// B8 = Z8L, RG8 = Z16R, GB8 = Z16L, RGBA8 = Z24).
enum class EfbCopyFormat : std::uint8_t {
    R4 = 0, R8_0x1 = 1, RA4 = 2, RA8 = 3, RGB565 = 4, RGB5A3 = 5, RGBA8 = 6, A8 = 7,
    R8 = 8, G8 = 9, B8 = 0xA, RG8 = 0xB, GB8 = 0xC,
};

// The copy format of UPE_Copy `copy`; 0xD, 0xE and 0xF (XFB) throw GxError with `at`.
[[nodiscard]] EfbCopyFormat efb_copy_format(std::uint32_t copy, std::uint32_t at);
// The texture format the copy is stored as (TexDecoder_GetEFBCopyBaseFormat): R4 I4; R8, G8,
// B8, A8 I8; RA4 IA4; RA8, RG8, GB8 IA8; RGB565, RGB5A3 and RGBA8 themselves.
[[nodiscard]] TextureFormat efb_copy_texture_format(EfbCopyFormat format);

// A copy to a texture, from the copy registers.
struct TextureCopy {
    EfbCopyFormat format = EfbCopyFormat::RGBA8;
    std::uint32_t efb_format = 0;  // BP 0x43 bits 0-2: RGB8_Z24, RGBA6_Z24, RGB565_Z16, Z24 (depth)
    bool intensity = false;        // UPE_Copy intensity_fmt && auto_conv: Dolphin's yuv
    bool half = false;             // UPE_Copy half_scale: a 2x2 box filter
    float gamma = 1.0f;            // s_gammaLUT[UPE_Copy gamma]
    // GetRAMCopyFilterCoefficients: row above (w0 + w1), the row (w2 + w3 + w4), below (w5 + w6).
    std::array<std::uint32_t, 3> filter{0, 64, 0};
    bool clamp_top = false, clamp_bottom = false;
};

// The texture a copy of the EFB rectangle `src` makes: width x height (src's, halved and
// truncated with half_scale: ResolveFramebufferCopyData's memory_width/height), padded up to
// whole blocks of its texture format. The padding texels are sampled like the others, from
// the EFB past the rectangle (as the GPU encoder does).
struct TextureCopySize {
    int width = 0, height = 0, padded_width = 0, padded_height = 0;
};
[[nodiscard]] TextureCopySize texture_copy_size(const TextureCopy& copy, Rect src);

// The EFB area sample_texture_copy reads for `src`: every pixel any texel samples, the rows
// above and below for the copy filter included, inside the EFB.
[[nodiscard]] Rect texture_copy_area(const TextureCopy& copy, Rect src);

// The texels of the copy, padded_width x padded_height, 0xAABBGGRR, rows top first.
// `pixels` is the EFB in `area` (texture_copy_area): colour as 0xAABBGGRR, or for a depth copy
// (efb_format 3) the 24-bit depth. Per texel, as WriteSampleFunction (SampleEFB0, SampleEFB):
//   - Texel (tx, ty) samples the pixel centre (src.x + tx + 0.5, src.y + ty + 0.5), or with
//     half_scale the corner (src.x + 2 tx + 1, src.y + 2 ty + 1): a colour copy filters it
//     linearly (the average of the 2x2 pixels), a depth copy point-samples pixel (+1, +1).
//     Columns clamp to the EFB; rows clamp to [top, bottom], the rectangle's own edge with
//     clamp_top / clamp_bottom, else the EFB's (Dolphin's clamp_tb).
//   - The sampled colour: RGB8_Z24 truncates the average and sets alpha to 255; RGBA6_Z24
//     rounds it to even, then (v & 0xFC) | (v >> 6); RGB565_Z16 rounds it to even, then
//     (v & 0xF8) | (v >> 5) for red and blue, (v & 0xFC) | (v >> 6) for green, alpha 255.
//     Depth: z >> 16, z >> 8 & 255, z & 255 as red, green, blue; alpha 255.
//   - The copy filter on red, green and blue, with the rows one sample above and below:
//     (above * f0 + row * f1 + below * f2) >> 6, & 0x1FF, at most 255; alpha is the row's.
//   - Gamma other than 1: round(pow(c / 255, 1 / gamma) * 255) on red, green and blue.
//   - Intensity: Y, U, V = (66 r + 129 g + 25 b + 16 * 256), (-38 r - 74 g + 112 b + 128 * 256),
//     (112 r - 94 g - 18 b + 128 * 256), each (v >> 8) + (v >> 7 & 1), as red, green, blue.
// The size of `pixels` not matching `area` throws GxError.
[[nodiscard]] std::vector<std::uint32_t> sample_texture_copy(const TextureCopy& copy, Rect src, Rect area,
                                                             std::span<const std::uint32_t> pixels);

// As above, writing into a caller-supplied padded image.
void sample_texture_into(const TextureCopy& copy, Rect src, Rect area,
                         std::span<const std::uint32_t> pixels, std::span<std::uint32_t> texels);

// Writes `texels` (padded_width x padded_height, 0xAABBGGRR) to MEM1 at `dest` in the tiled
// layout of `format`'s texture format: blocks left to right, a row of blocks every `stride`
// bytes, texels row-major in a block. Per texel, as the encoders (WriteC4Encoder, ...):
//   R4: r >> 4, two per byte, the first in the high nibble. R8 / R8_0x1, G8, B8, A8: that
//   channel. RA4: (a >> 4) << 4 | r >> 4. RA8: a, r. RG8: g, r. GB8: b, g.
//   RGB565: (r >> 3) << 11 | (g >> 2) << 5 | b >> 3, big-endian.
//   RGB5A3: alpha above 223 (Dolphin's a > 0.878): 0x8000 | (r >> 3) << 10 | (g >> 3) << 5 |
//   b >> 3; else (a >> 5) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | b >> 4, big-endian.
//   RGBA8: 64-byte blocks, the a, r pairs of the 16 texels, then their g, b pairs.
// Padded sizes that are not whole blocks, a texel count that does not match, or an area past
// MEM1 throw GxError (with `dest`) before anything is written.
void encode_efb_copy(EfbCopyFormat format, std::span<const std::uint32_t> texels, int padded_width,
                     int padded_height, std::span<std::uint8_t> mem1, std::uint32_t dest, std::uint32_t stride,
                     Mem1Writes writes = {});

}  // namespace ezy::gc::gx
