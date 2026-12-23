#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "gc/gx/backend.hpp"
#include "gc/gx/gx_state.hpp"

namespace ezy::gc::gx {

// BP 0x00 GenMode bits 14-15 (BPMemory.h CullMode).
enum class CullMode : std::uint8_t { None, Back, Front, All };

struct PrimitiveRange {
    std::uint8_t primitive;
    std::size_t count;
};
// Triangles as indices of `vertices`, three each, for all the ranges in a row.
std::vector<std::uint32_t> assemble_indices(std::span<const PrimitiveRange> ranges,
                                            std::span<const ClipVertex> vertices, CullMode cull,
                                            std::vector<std::uint32_t> out = {});
// The same with the vertices themselves.
std::vector<ClipVertex> assemble_batch(std::span<const PrimitiveRange> ranges,
                                       std::span<const ClipVertex> vertices, CullMode cull,
                                       std::vector<ClipVertex> out = {});

// Turns a primitive's transformed vertices into a triangle list (3 vertices a triangle), as
// Dolphin's IndexGenerator.cpp (master, read 2026-11-28) orders them, then culls on the CPU.
// `primitive` is gx::Primitive (opcode bits 3-6). The vertices are those the loader actually
// gave: a vertex skipped for its 0xFF/0xFFFF position index is simply absent, and the
// primitive is assembled from the ones left (Dolphin hands IndexGenerator the loaded count).
//   quads (and quads2): (i, i+1, i+2), (i, i+2, i+3) for each whole group of 4; when exactly 3
//     vertices remain after them, one triangle (AddQuads); otherwise the rest is dropped.
//   triangles: each whole group of 3.
//   strip: triangle k is (k, k+1, k+2) for even k, (k, k+2, k+1) for odd k, so every
//     triangle keeps the first one's winding (AddStrip).
//   fan: (0, k+1, k+2).
//   lines, line strips, points: throw GxError (not implemented yet).
// Culling (Dolphin's software Clipper.cpp IsBackface and CPUCull): with the homogeneous
// determinant d = (x0 w2 - x2 w0) y1 + (x2 y0 - x0 y2) w1 + (y2 w0 - y0 w2) x1 of the
// Direct3D clip positions (y up), d > 0 is counter-clockwise on screen: the GameCube's back
// face. Back culls d > 0, front culls d <= 0, all culls everything. (The determinant does not
// change with the pixel centre shift; the caller's cull_mode() swaps back and front when
// transform() mirrored x, see draw_state.hpp.)
std::vector<ClipVertex> assemble(std::uint8_t primitive, std::span<const ClipVertex> vertices, CullMode cull);

}  // namespace ezy::gc::gx
