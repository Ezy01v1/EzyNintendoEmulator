#pragma once

#include "gc/gx/backend.hpp"
#include "gc/gx/gx_state.hpp"
#include "gc/gx/primitives.hpp"

namespace ezy::gc::gx {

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
//   end. A wider range (Dolphin's "oversized depth range", which it computes in the vertex
//   shader) throws GxError.
// - depth: BP 0x40 ZMODE: test enable bit 0, function bits 1-3, update bit 4. Updates need
//   the test (Dolphin's backends: "if the test is disabled write is disabled too"). With late
//   Z and constant U24 Z-texture replacement, BP 0xF4/0xF5 and the last active texture select
//   the depth. Per-pixel Z textures need the texture and TEV pipeline (Tasks 4–5).
// The blend, textures, pixel shader and EFB format keep their defaults (Tasks 4-5).
DrawState draw_state(const State& state);

// BP 0x00 bits 14-15, with back and front swapped when XF wd < 0 (transform() then mirrors x,
// which flips the winding that Dolphin's clip-space test sees).
CullMode cull_mode(const State& state);

}  // namespace ezy::gc::gx
