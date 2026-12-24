#pragma once

#include <span>
#include <vector>

#include "gc/gx/backend.hpp"
#include "gc/gx/gx_state.hpp"
#include "gc/gx/vertex_loader.hpp"

namespace ezy::gc::gx {

// XF on the CPU (design, "Piezas": "Transformación en la CPU"): turns the loader's vertices into
// Direct3D clip-space vertices with their two lit colour channels and eight texture
// coordinates, as Dolphin's vertex shader does. Sources (Dolphin master, VideoCommon, read
// 2026-11-28): VertexShaderGen.cpp (GenerateVertexShaderCode, WriteVertexBody,
// WriteTexCoordTransforms, WriteTransformMatrices), LightingShaderGen.cpp
// (GenerateLightingShaderHeader, GenerateLightShader) and VertexShaderManager.cpp
// (LoadProjectionMatrix, SetConstants: lights, materials, pixel centre correction).
//
// Per vertex:
// - Position: p = M * (x, y, z, 1), M the 3x4 position matrix of the vertex's matrix index.
// - Normal: n = normalize(N * normal), N the 3x3 normal matrix of index & 31.
//   Lighting uses the last decoded raw normal when the vertex omits it. A zero normal gives
//   zero diffuse contribution. The regular normal texgen still reads the vertex attribute.
// - Projection (XF 0x1020-0x1026), into the GameCube's clip space (x, y, z, w):
//     perspective:  (p0 x + p1 z,  p2 y + p3 z,  p4 z + p5,  -z)
//     orthographic: (p0 x + p1,    p2 y + p3,    p4 z + p5,  1)
//   The GameCube keeps -w <= z <= 0; its 24-bit depth is farZ + zRange * z / w.
// - To Direct3D (the mapping; draw_state() gives the matching viewport):
//   x, y: Dolphin's pixel centre correction. pcc = (7/12 - 1/2) * 2 / (2 wd) for x and
//     * 2 / (2 ht) for y; x' = x sign(pcc_x) - w pcc_x, y' = y sign(-pcc_y) - w pcc_y. The sign
//     flips undo a negative-width viewport and the usual negative ht (y up on the GameCube,
//     y down in the EFB), and the shift puts Direct3D's pixel centre (1/2) at the GameCube's
//     7/12.
//   z: zRange >= 0: z' = z + w; zRange < 0: z' = -z. With the viewport depth range
//     [min, max] = [min(farZ - zRange, farZ), max(...)] / (2^24 - 1), Direct3D's depth
//     min + (z'/w)(max - min) is then exactly (farZ + zRange z/w) / (2^24 - 1): the D24 buffer
//     holds the GameCube's 24-bit depth (read_depth gives it back, clears match). Direct3D
//     clips 0 <= z' <= w, which is the GameCube's -w <= z <= 0 in both cases. (A range end
//     one step past 0..2^24 - 1, as the SDK's zRange = farZ = 2^24, is clamped: draw_state.hpp.)
//   Deviation: Dolphin instead writes z' = -z with the reversed range 1 - depth / 2^24 (its
//     "reverse Z", for precision with a flipped compare) and scales by 2^24; here the depth
//     buffer holds the depth itself, so compares need no flip. Near the far plane z + w loses
//     up to one float ulp of w, about one 24-bit depth step.
// - Colour channels (LightingShaderGen): the input colour is the vertex colour as Dolphin picks
//   it (VertexShaderGen: colour 0 is the vertex's colour 0, or its colour 1 when only colour 1
//   is present; colour 1 is the vertex's colour 1 only when both are present); a channel the
//   vertex lacks is Dolphin's missing_color_value, white (0xFFFFFFFF, Config
//   iMissingColorValue's default), which the loader already gives (LoadedVertex::color). So a
//   channel whose material or ambient source is "vertex" reads white when the vertex has no
//   colour. Then, in integers:
//     mat  = material register or round(colour * 255)   (alpha: the alpha channel's source)
//     lacc = ambient register or vertex colour if lighting is on, else 255 (alpha likewise)
//     lacc += round(attn * diffuse * light colour) for every enabled light of the mask
//     lacc = clamp(lacc, 0, 255);  out = (mat * (lacc + (lacc >> 7))) >> 8, / 255.
//   Attenuation (GenerateLightShader): none/dir: ldir = normalize(lpos - p), attn = 1;
//   spec: attn from the half-angle direction and the cos/dist coefficients; spot: the angle
//   (cos coefficients) over k0 + k1 d + k2 d^2. Diffuse: none (1), sign (dot(ldir, n)),
//   clamp (max(0, dot)). Light registers as VertexShaderManager: colour R in bits 24-31,
//   a distance attenuation of all zeros becomes (0.00001, 0, 0), the direction normalized in
//   double precision. With XF numColorChans 0 colour 0 is (0,0,0,0); with 0 or 1, colour 1 is.
// - Texture coordinates (num tex gens of XF 0x103F; the rest are (0, 0, 0)): the source row
//   (position, normal, tangent, binormal, texture coordinate n; AB11 sets z = 1; NaN becomes 1), then:
//     regular: the 2x4 (z = 1) or 3x4 texture matrix of the vertex's index; with dual
//       texture transform (XF 0x1012), optionally normalized, then the 3x4 post matrix of
//       the post tex gen's row index (rows wrap at 64); finally, if z == 0, xy = clamp(xy / 2,
//       -1, 1).
//     emboss (bump maps): an earlier generator's result plus (L . T, L . B, 0), L the direction to
//       one light and T, B the vertex's tangent and binormal, turned by N.
//     color0 / color1: (lit colour r, g, 1) of that channel, before numColorChans zeroes it.
//
// Throws GxError (naming the XF register) for what is not defined: a source row above
// tex7, and the diffuse function 3. The undefined XF numColorChans 3 is treated as 2.
// Deviation: Dolphin's "if length(ldir) == 0 use the normal" never fires on a GPU (normalize
// of a zero vector is NaN there); here a light exactly at the vertex uses the normal.
std::vector<ClipVertex> transform(const State& state, std::span<const LoadedVertex> vertices,
                                  std::vector<ClipVertex> out = {});
// The same a vertex and a component at a time: for hosts without SSE2, and for the tests to
// compare with, bit for bit.
std::vector<ClipVertex> transform_scalar(const State& state, std::span<const LoadedVertex> vertices,
                                         std::vector<ClipVertex> out = {});

}  // namespace ezy::gc::gx
