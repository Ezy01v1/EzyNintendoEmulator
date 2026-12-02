#pragma once

#include <memory>

#include "gc/gx/backend.hpp"

namespace ezy::gc::gx {

// The GX on Direct3D 11 (design, "Piezas": ezy_gc_d3d11). A headless device of its own (no
// window, no swap chain): the frontend's renderer is not involved, because every EFB copy is
// read back to RAM.
//
// - Device: D3D11CreateDevice with D3D_DRIVER_TYPE_HARDWARE, or D3D_DRIVER_TYPE_WARP (Direct3D's
//   software rasterizer, the same pixels on every Windows 10/11 PC) when `warp`; feature level
//   11_0; never the debug layer (it may not be installed).
// - EFB: a 640x528 R8G8B8A8_UNORM render target and a D24_UNORM_S8_UINT depth buffer, both
//   zero at creation. Reads copy the whole target to a staging texture of the same format
//   (CopyResource: a depth-stencil resource can only be copied whole) and Map it.
// - Shaders: HLSL compiled at run time with D3DCompile (d3dcompiler_47.dll). This task's draw
//   is a pass-through vertex shader (clip-space position, colour 0) and a pixel shader that
//   outputs the interpolated colour 0.
// - Draw: viewport (with its depth range), scissor, depth (enable, function, update) and the
//   colour/alpha update masks of the DrawState (gx::draw_state derives them from the GX
//   registers). No culling here: gx::assemble culls on the CPU. An empty viewport or scissor
//   draws nothing. A blend mode other than None or a bound texture throws BackendError until
//   Tasks 4 and 5 implement them.
// - Clear: a full-screen triangle scissored to the rectangle (not ClearView, which has no depth
//   and no per-channel mask): its pixel shader outputs the colour and, through SV_Depth, the
//   depth; the blend write mask picks RGB and/or alpha, the depth test is ALWAYS with writes
//   only when depth is cleared.
// - Errors: any failed HRESULT throws BackendError naming the call and the HRESULT in hex.
[[nodiscard]] std::unique_ptr<Backend> make_d3d11_backend(bool warp);

}  // namespace ezy::gc::gx
