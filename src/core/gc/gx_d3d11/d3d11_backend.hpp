#pragma once

#include <filesystem>
#include <memory>
#include <string>

#include "gc/gx/backend.hpp"

namespace ezy::gc::gx {

// The GX on Direct3D 11 (design, "Piezas": ezy_gc_d3d11). A headless device of its own (no
// window, no swap chain): the frontend's renderer is not involved, because every EFB copy is
// read back to RAM.
//
// - Device: D3D11CreateDevice with D3D_DRIVER_TYPE_HARDWARE, or D3D_DRIVER_TYPE_WARP (Direct3D's
//   software rasterizer, the same pixels on every Windows 10/11 PC) when `warp`; feature level
//   11_0; never the debug layer (it may not be installed).
// - EFB: a 640x528 R8G8B8A8_TYPELESS colour target (an UNORM view, and an UINT view for logic
//   ops) and a D24_UNORM_S8_UINT depth buffer, both zero at creation. Reads copy the whole
//   target to a staging texture of the same format (CopyResource: a depth-stencil resource can
//   only be copied whole) and Map it.
// - Shaders: HLSL compiled at run time with D3DCompile (d3dcompiler_47.dll). The draw's vertex
//   shader passes the position, both colour channels and the eight texture coordinates; its
//   pixel shader is generated from the DrawState's PixelShaderKey (hlsl_gen.hpp) and cached
//   per key, with PixelConstants in constant buffer b0 and texture map i in t<i>/s<i>.
//   With a `shader_cache` file (shader_cache.hpp) the ones compiled in earlier runs are created
//   with the device, and new ones are added to it. PixelShaders says what a draw does with a key
//   that has no shader yet: compiling one takes some 25 ms, which the player sees as a pause.
// - Draw: viewport (with its depth range), scissor, depth (enable, function, update), the
//   textures the TEV stages sample (a sampling stage without a texture throws BackendError),
//   and the BlendState: dual-source blending (the 8-bit TEV alpha is the second output) with
//   separate colour and alpha factors and subtract as reverse subtract, or a Direct3D 11.1
//   logic op on the UINT view (BackendError if the device has no logic ops), with the colour
//   and alpha write masks. No culling here: gx::assemble culls on the CPU. An empty viewport or
//   scissor draws nothing.
// - Clear: a full-screen triangle scissored to the rectangle (not ClearView, which has no depth
//   and no per-channel mask): its pixel shader outputs the colour and, through SV_Depth, the
//   depth; the blend write mask picks RGB and/or alpha, the depth test is ALWAYS with writes
//   only when depth is cleared.
// - Scale: with `scale` 2 to 4, the EFB drawn into has that many times the pixels each way, for
//   sharper pictures than the console's. What the game reads (read_*, read_copy) still is
//   640x528, the middle one of each group of pixels; copy_texture and show_copy give the larger
//   size where the copy was made with it.
// - Errors: any failed HRESULT throws BackendError with d3d11_error_message.
enum class PixelShaders {
    Own,         // it waits for the key's own shader
    Background,  // it uses the general shader (hlsl_gen.hpp) until the key's own is compiled
    General,     // always the general shader: for the tests
};
[[nodiscard]] std::unique_ptr<Backend> make_d3d11_backend(bool warp, bool anisotropic = false,
                                                         const std::filesystem::path& shader_cache = {},
                                                         int scale = 1, PixelShaders shaders = PixelShaders::Own);

// The message of a failed Direct3D call `call` (an HRESULT `hr`): the call and the HRESULT in
// hex; for DXGI_ERROR_DEVICE_REMOVED and DXGI_ERROR_DEVICE_RESET (a lost device), also the
// device's GetDeviceRemovedReason, `removed_reason`.
[[nodiscard]] std::string d3d11_error_message(const char* call, long hr, long removed_reason);

}  // namespace ezy::gc::gx
