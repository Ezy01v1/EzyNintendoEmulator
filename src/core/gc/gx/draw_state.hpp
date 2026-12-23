#pragma once

#include "gc/gx/backend.hpp"
#include "gc/gx/gx_state.hpp"
#include "gc/gx/pixel_key.hpp"
#include "gc/gx/primitives.hpp"

namespace ezy::gc::gx {

// BP 0x22 (SU_LPSIZE): the line width in bits 0-7 and the point size in bits 8-15, in sixths of
// a pixel; how much a texture coordinate grows across them in bits 16-18 and 19-21 (0, 1/16,
// 1/8, 1/4, 1/2, 1). BP 0x30 + 2n bits 18 and 19 choose the coordinates, for lines and points.
LineStyle line_style(const State& state);
// For a depth range out of 0..2^24 - 1 (DrawState::depth_scale); nothing for the others.
void stretch_depth(const DrawState& draw, std::span<ClipVertex> vertices);

// The parts of a DrawState that this task owns, from the GX registers (Dolphin master,
// VideoCommon/BPFunctions.cpp ComputeScissorRects and SetScissorAndViewport, read 2026-11-28):
// - scissor: BP 0x20 (top-left) and 0x21 (bottom-right), x in bits 12-22, y in bits 0-10, an
//   inclusive rectangle; BP 0x59 the offset, x bits 0-8 and y bits 10-18, in units of 2
//   pixels. As ComputeScissorRects: for each axis, the offset plus -4096..4096 in steps of
//   1024 gives the ranges [start - off, end - off + 1) clamped to the EFB; of all the
//   rectangles the best is the one covering most of the viewport, then the largest (ties:
//   the first generated). No rectangle (left > right, top > bottom or all off the EFB): an
//   empty scissor, nothing drawn. (The SDK's +342 in both cancels.)
// - viewport: XF 0x101A-0x101F minus the chosen rectangle's offset: x = xOrig - xoff - wd,
//   y = yOrig - yoff + ht, width 2 wd, height -2 ht, made positive by moving the origin (as
//   SetScissorAndViewport; transform() mirrors x / y to match). Depth range
//   [min(farZ - zRange, farZ), max(...)] / (2^24 - 1), see transform.hpp; Dolphin divides by
//   2^24, here 2^24 - 1 so the D24 buffer holds the 24-bit depth. The range is clamped to
//   [0, 1] (as Dolphin without depth clamp) when its ends lie within one step of 0..2^24 - 1:
//   the SDK's (and MKDD's) zRange = farZ = 2^24 then loses at most one depth step at the far
//   end. A wider one (Dolphin's "oversized depth range") goes to
//   depth_scale and depth_offset; what lies outside the buffer's range is clipped.
// - depth: BP 0x40 ZMODE: test enable bit 0, function bits 1-3, update bit 4. Updates need
//   the test (Dolphin's backends: "if the test is disabled write is disabled too"). With late
//   Z and constant U24 Z-texture replacement, BP 0xF4/0xF5 and the last active texture select
//   the depth. Per-pixel Z textures need the texture and TEV pipeline (Tasks 4–5).
// - pixel: make_pixel_key and pixel_constants (pixel_key.hpp); efb_format: BP 0x43 bits 0-2.
// - blend: BP 0x41 as Dolphin's BlendingState::Generate (RenderState.cpp): colour updates need
//   bit 3, alpha updates bit 4 and an RGBA6 EFB, and neither happens when the alpha test always
//   fails. Blending (bit 0): subtract (bit 11) is dst - src with factors one; otherwise the
//   factors (source bits 8-10, destination bits 5-7), without the destination alpha on an EFB
//   that has none (DstAlpha -> One, InvDstAlpha -> Zero), and for alpha the colour factors
//   become the alpha ones; BP 0x42's constant alpha (bit 8) writes alpha unblended. Otherwise a
//   logic op (bit 1, mode bits 12-15), where NoOp only turns colour writes off. A channel that is
//   not written keeps the factors (zero, one).
// The textures are bound by TextureCache::bind_draw_textures.
DrawState draw_state(const State& state);

// BP 0x00 bits 14-15, with back and front swapped when XF wd < 0 (transform() then mirrors x,
// which flips the winding that Dolphin's clip-space test sees).
CullMode cull_mode(const State& state);

}  // namespace ezy::gc::gx
