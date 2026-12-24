#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "gc/gx/gx_state.hpp"

namespace ezy::gc::gx {

// A primitive command's type: opcode bits 3-6 (OpcodeDecoding.h's GX_PRIMITIVE_MASK 0x78 >> 3).
enum class Primitive : std::uint8_t {
    Quads = 0,
    Quads2 = 1,  // nonstandard, the same as Quads
    Triangles = 2,
    TriangleStrip = 3,
    TriangleFan = 4,
    Lines = 5,
    LineStrip = 6,
    Points = 7,
};

// One vertex as the loader decodes it, before any transform (design, "Cargador de vértices").
// - pos: x, y, z (z = 0 for an xy position, as Dolphin's 2-component position).
// - normal, tangent, binormal: NBT data is normal, then tangent, then binormal (Dolphin's
//   order: VertexLoader_Normal's caches and VertexShaderGen's rawtangent = normals[1]). All 0
//   when absent; tangent and binormal 0 unless the format is NBT.
// - color[i] is channel i (Color0, Color1), RGBA8 with R in bits 0-7, G 8-15, B 16-23, A 24-31
//   (Dolphin's vertex color layout, DXGI R8G8B8A8 in memory). color_count = 1 + the highest
//   channel present (0 when none); a channel not present reads 0xFFFFFFFF (Dolphin's
//   missing_color_value default). color_mask has bit i set when channel i is present (the
//   transform picks the colours by it, as Dolphin's VertexShaderGen).
// - tex[n] is texture coordinate n (s, t; t = 0 for an s-only coordinate); tex_count = 1 + the
//   highest coordinate present; an absent coordinate reads 0, 0.
// - pos_matrix and tex_matrix[n]: the vertex's matrix index byte & 0x3F when present, else
//   XF's MATRIXINDA/B (0x1018/0x1019) fields, as Dolphin's SWVertexLoader.
struct LoadedVertex {
    float pos[3]{};
    float normal[3]{}, binormal[3]{}, tangent[3]{};
    std::uint32_t color[2]{};  // RGBA8
    float tex[8][2]{};
    std::uint8_t pos_matrix = 0;
    std::uint8_t tex_matrix[8]{};
    bool has_normal = false;
    std::uint8_t color_count = 0, tex_count = 0;
    std::uint8_t color_mask = 0;
};

// Decodes `count` vertices of VAT group `vat` (0-7) from a primitive's vertex data, which must
// be count times the vertex size exactly. Indexed attributes read MEM1 at the CP array's base +
// index * stride (big-endian); data outside `mem1` throws GxError with its address. A vertex
// whose indexed position has an index of all ones (0xFF / 0xFFFF) is skipped, as Dolphin's
// m_vertexSkip, so the result can hold fewer than `count`. A color of format 6 or 7 (present,
// direct or indexed) throws GxError (Dolphin: "Invalid color format").
//
// Formats (VideoCommon VertexLoader_Position/Normal/Color/TextCoord.cpp, CPMemory.h; master,
// read 2026-11-28): components u8/s8/u16/s16/f32 (formats 5-7 read as f32, Dolphin's
// InvalidFloat5-7). Positions and texture coordinates are scaled by 1 / 2^frac (VAT PosFrac,
// TexNFrac) except floats; ByteDequant (VAT_A bit 30) is ignored, as Dolphin. Normals are
// scaled by Dolphin's FracAdjust: s8 / 2^6, u8 / 2^7, s16 / 2^14, u16 / 2^15, floats as they
// are. An indexed NBT normal with NormalIndex3 (VAT_A bit 31) reads three indices: the normal
// from entry i0, the tangent from entry i1 + 3 components, the binormal from entry i2 + 6.
// Colors: RGB565 (5/6 bits widened by replicating the top bits), RGB888, RGB888x (4 bytes, the
// 4th ignored), RGBA4444, RGBA6666 (24 bits), RGBA8888; RGB formats have alpha 0xFF.
// The attributes are in the order the hardware sends them: position matrix, texture matrices
// 0-7, position, normal, colors 0-1, texture coordinates 0-7.
std::vector<LoadedVertex> load_vertices(const State& state, std::uint8_t vat, std::span<const std::uint8_t> data,
                                        std::uint16_t count, std::span<const std::uint8_t> mem1);

// Append one primitive to a display-list batch. Skipped indices do not count toward its range.
void append_vertices(std::vector<LoadedVertex>& out, const State& state, std::uint8_t vat,
                     std::span<const std::uint8_t> data, std::uint16_t count, std::span<const std::uint8_t> mem1);

struct PrimitiveRange;

// Whether the vertices of the current format have a normal.
[[nodiscard]] inline bool loads_normals(const State& state) { return (state.vertex_format().vcd_lo >> 11 & 3) != 0; }

// Consecutive primitive commands of one VAT group, whole, as the FIFO or a display list has them.
struct RawBatch {
    std::span<const std::uint8_t> commands;
    std::size_t last = 0;  // where the last command starts
    std::uint32_t vertex_bytes = 0;
    std::uint8_t vat = 0;
};
// Decodes a batch into empty vectors.
void load_batch(const RawBatch& batch, const State& state, std::span<const std::uint8_t> mem1,
                std::vector<PrimitiveRange>& ranges, std::vector<LoadedVertex>& vertices);
// Gives `state` the batch's last normal, if it has one, without decoding the rest.
void take_last_normal(const RawBatch& batch, State& state, std::span<const std::uint8_t> mem1);

// The bytes the loader reads for one vertex of VAT group `vat`, from its own decoding plan. It
// equals VertexFormat::vertex_size (load_vertices asserts it); throws GxError where that is
// nullopt (a direct color of an undefined format, whose size is unknown).
std::uint32_t loader_vertex_size(const State& state, std::uint8_t vat);

}  // namespace ezy::gc::gx
