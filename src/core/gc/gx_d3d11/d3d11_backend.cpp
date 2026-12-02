#include "gc/gx_d3d11/d3d11_backend.hpp"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
// winuser.h's DrawState macro (DrawStateA/W) would rename gx::DrawState below.
#undef DrawState

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <tuple>
#include <vector>

namespace ezy::gc::gx {

namespace {

using Microsoft::WRL::ComPtr;

void check(HRESULT hr, const char* call) {
    if (FAILED(hr)) {
        char code[16];
        std::snprintf(code, sizeof code, "0x%08X", static_cast<unsigned>(hr));
        throw BackendError(std::string("Direct3D 11: ") + call + " failed with HRESULT " + code);
    }
}

// This task's shaders: the draw passes clip-space vertices and colour 0 through; the clear is
// a full-screen triangle whose pixels are the clear colour and depth (scissored to the
// rectangle).
constexpr char kShaderSource[] = R"(
struct DrawIn { float4 pos : POSITION; float4 color0 : COLOR0; };
struct DrawOut { float4 pos : SV_Position; float4 color0 : COLOR0; };
DrawOut vs_draw(DrawIn v) { DrawOut o; o.pos = v.pos; o.color0 = v.color0; return o; }
float4 ps_draw(DrawOut v) : SV_Target { return v.color0; }

cbuffer ClearConstants : register(b0) { float4 clear_color; float clear_depth; float3 clear_pad; };
float4 vs_clear(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2, id & 2);  // (0,0) (2,0) (0,2): covers the screen
    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
}
struct ClearOut { float4 color : SV_Target; float depth : SV_Depth; };
ClearOut ps_clear(float4 pos : SV_Position) { ClearOut o; o.color = clear_color; o.depth = clear_depth; return o; }
)";

ComPtr<ID3DBlob> compile(const char* entry, const char* target) {
    ComPtr<ID3DBlob> code, errors;
    const HRESULT hr = D3DCompile(kShaderSource, sizeof kShaderSource - 1, "gx_d3d11", nullptr, nullptr, entry, target,
                                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr)) {
        std::string message = std::string("D3DCompile(") + entry + ")";
        if (errors) message += ": " + std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
        check(hr, message.c_str());
    }
    return code;
}

struct ClearConstants {
    float color[4];
    float depth;
    float pad[3];
};

D3D11_COMPARISON_FUNC comparison(CompareFunc f) {
    switch (f) {
        case CompareFunc::Never: return D3D11_COMPARISON_NEVER;
        case CompareFunc::Less: return D3D11_COMPARISON_LESS;
        case CompareFunc::Equal: return D3D11_COMPARISON_EQUAL;
        case CompareFunc::LessEqual: return D3D11_COMPARISON_LESS_EQUAL;
        case CompareFunc::Greater: return D3D11_COMPARISON_GREATER;
        case CompareFunc::NotEqual: return D3D11_COMPARISON_NOT_EQUAL;
        case CompareFunc::GreaterEqual: return D3D11_COMPARISON_GREATER_EQUAL;
        case CompareFunc::Always: break;
    }
    return D3D11_COMPARISON_ALWAYS;
}

class D3d11Backend final : public Backend {
public:
    explicit D3d11Backend(bool warp);

    void draw(const DrawState& state, std::span<const ClipVertex> triangles) override;
    void clear(Rect rect, std::uint32_t rgba, std::uint32_t z, bool color, bool alpha, bool depth) override;
    void read_color(Rect rect, std::span<std::uint32_t> rgba) override;
    void read_depth(Rect rect, std::span<std::uint32_t> z24) override;
    TextureHandle texture(const TextureKey& key, int w, int h, std::span<const std::uint32_t> rgba8) override;

private:
    ID3D11DepthStencilState* depth_state(bool enable, D3D11_COMPARISON_FUNC func, bool write);
    ID3D11BlendState* write_mask_state(bool color, bool alpha);
    void set_scissor(Rect rect);
    // Copies `source` to `staging` and gives the rectangle's 32-bit texels, row by row.
    void read_back(ID3D11Texture2D* source, ID3D11Texture2D* staging, Rect rect, std::span<std::uint32_t> out,
                   std::uint32_t mask);

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Texture2D> color_, depth_, color_staging_, depth_staging_;
    ComPtr<ID3D11RenderTargetView> rtv_;
    ComPtr<ID3D11DepthStencilView> dsv_;
    ComPtr<ID3D11VertexShader> vs_draw_, vs_clear_;
    ComPtr<ID3D11PixelShader> ps_draw_, ps_clear_;
    ComPtr<ID3D11InputLayout> layout_;
    ComPtr<ID3D11Buffer> vertices_, clear_constants_;
    UINT vertex_capacity_ = 0;
    ComPtr<ID3D11RasterizerState> rasterizer_;
    std::map<std::tuple<bool, int, bool>, ComPtr<ID3D11DepthStencilState>> depth_states_;
    std::map<int, ComPtr<ID3D11BlendState>> blend_states_;
    std::vector<ComPtr<ID3D11Texture2D>> textures_;
};

D3d11Backend::D3d11Backend(bool warp) {
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    check(D3D11CreateDevice(nullptr, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1,
                            D3D11_SDK_VERSION, &device_, nullptr, &context_),
          warp ? "D3D11CreateDevice (WARP)" : "D3D11CreateDevice (hardware)");

    // The EFB.
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = kEfbWidth;
    desc.Height = kEfbHeight;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    check(device_->CreateTexture2D(&desc, nullptr, &color_), "CreateTexture2D (EFB colour)");
    check(device_->CreateRenderTargetView(color_.Get(), nullptr, &rtv_), "CreateRenderTargetView (EFB)");
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    check(device_->CreateTexture2D(&desc, nullptr, &color_staging_), "CreateTexture2D (EFB colour staging)");

    desc.Format = DXGI_FORMAT_R24G8_TYPELESS;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    desc.CPUAccessFlags = 0;
    check(device_->CreateTexture2D(&desc, nullptr, &depth_), "CreateTexture2D (EFB depth)");
    D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    check(device_->CreateDepthStencilView(depth_.Get(), &dsv, &dsv_), "CreateDepthStencilView (EFB)");
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    check(device_->CreateTexture2D(&desc, nullptr, &depth_staging_), "CreateTexture2D (EFB depth staging)");
    // Zero both, as the description promises (Direct3D does not guarantee it).
    const float zero[4] = {0, 0, 0, 0};
    context_->ClearRenderTargetView(rtv_.Get(), zero);
    context_->ClearDepthStencilView(dsv_.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);

    // Shaders.
    const auto vs_draw = compile("vs_draw", "vs_5_0");
    check(device_->CreateVertexShader(vs_draw->GetBufferPointer(), vs_draw->GetBufferSize(), nullptr, &vs_draw_),
          "CreateVertexShader (draw)");
    const auto ps_draw = compile("ps_draw", "ps_5_0");
    check(device_->CreatePixelShader(ps_draw->GetBufferPointer(), ps_draw->GetBufferSize(), nullptr, &ps_draw_),
          "CreatePixelShader (draw)");
    const auto vs_clear = compile("vs_clear", "vs_5_0");
    check(device_->CreateVertexShader(vs_clear->GetBufferPointer(), vs_clear->GetBufferSize(), nullptr, &vs_clear_),
          "CreateVertexShader (clear)");
    const auto ps_clear = compile("ps_clear", "ps_5_0");
    check(device_->CreatePixelShader(ps_clear->GetBufferPointer(), ps_clear->GetBufferSize(), nullptr, &ps_clear_),
          "CreatePixelShader (clear)");
    const D3D11_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(ClipVertex, pos), D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(ClipVertex, color), D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    check(device_->CreateInputLayout(elements, 2, vs_draw->GetBufferPointer(), vs_draw->GetBufferSize(), &layout_),
          "CreateInputLayout");

    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(ClearConstants);
    cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    check(device_->CreateBuffer(&cb, nullptr, &clear_constants_), "CreateBuffer (clear constants)");

    D3D11_RASTERIZER_DESC raster{};
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_NONE;  // gx::assemble culls on the CPU
    raster.DepthClipEnable = TRUE;
    raster.ScissorEnable = TRUE;
    check(device_->CreateRasterizerState(&raster, &rasterizer_), "CreateRasterizerState");

    context_->OMSetRenderTargets(1, rtv_.GetAddressOf(), dsv_.Get());
    context_->RSSetState(rasterizer_.Get());
}

ID3D11DepthStencilState* D3d11Backend::depth_state(bool enable, D3D11_COMPARISON_FUNC func, bool write) {
    auto& slot = depth_states_[{enable, static_cast<int>(func), write}];
    if (!slot) {
        D3D11_DEPTH_STENCIL_DESC desc{};
        desc.DepthEnable = enable ? TRUE : FALSE;
        desc.DepthWriteMask = write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        desc.DepthFunc = func;
        check(device_->CreateDepthStencilState(&desc, &slot), "CreateDepthStencilState");
    }
    return slot.Get();
}

ID3D11BlendState* D3d11Backend::write_mask_state(bool color, bool alpha) {
    const int mask = (color ? D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE : 0) |
                     (alpha ? D3D11_COLOR_WRITE_ENABLE_ALPHA : 0);
    auto& slot = blend_states_[mask];
    if (!slot) {
        D3D11_BLEND_DESC desc{};
        desc.RenderTarget[0].BlendEnable = FALSE;
        desc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        desc.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
        desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        desc.RenderTarget[0].RenderTargetWriteMask = static_cast<UINT8>(mask);
        check(device_->CreateBlendState(&desc, &slot), "CreateBlendState");
    }
    return slot.Get();
}

void D3d11Backend::set_scissor(Rect rect) {
    const D3D11_RECT r{rect.x, rect.y, rect.x + rect.width, rect.y + rect.height};
    context_->RSSetScissorRects(1, &r);
}

void D3d11Backend::draw(const DrawState& state, std::span<const ClipVertex> triangles) {
    if (triangles.size() % 3 != 0) {
        throw BackendError("draw: " + std::to_string(triangles.size()) + " vertices are not whole triangles");
    }
    if (state.blend.mode != BlendMode::None) throw BackendError("draw: blending is not implemented yet (Task 5)");
    for (const TextureHandle& t : state.textures) {
        if (t.id != 0) throw BackendError("draw: textures are not implemented yet (Task 4)");
    }
    // Nothing can be drawn into an empty viewport or scissor (Direct3D needs a viewport of
    // positive size; draw_state gives an empty scissor when the GX one covers no pixel).
    if (triangles.empty() || state.viewport.width <= 0 || state.viewport.height <= 0 || state.scissor.width <= 0 ||
        state.scissor.height <= 0) {
        return;
    }

    const auto bytes = static_cast<UINT>(triangles.size_bytes());
    if (bytes > vertex_capacity_) {
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = std::max<UINT>(bytes, 64 * 1024);
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        vertices_.Reset();
        check(device_->CreateBuffer(&desc, nullptr, &vertices_), "CreateBuffer (vertices)");
        vertex_capacity_ = desc.ByteWidth;
    }
    D3D11_MAPPED_SUBRESOURCE mapped;
    check(context_->Map(vertices_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "Map (vertices)");
    std::memcpy(mapped.pData, triangles.data(), bytes);
    context_->Unmap(vertices_.Get(), 0);

    const D3D11_VIEWPORT vp{state.viewport.x,     state.viewport.y,         state.viewport.width,
                            state.viewport.height, state.viewport.min_depth, state.viewport.max_depth};
    context_->RSSetViewports(1, &vp);
    set_scissor(state.scissor);
    context_->OMSetDepthStencilState(depth_state(state.depth.enable, comparison(state.depth.func), state.depth.update), 0);
    context_->OMSetBlendState(write_mask_state(state.blend.color_update, state.blend.alpha_update), nullptr, 0xFFFFFFFF);
    const UINT stride = sizeof(ClipVertex), offset = 0;
    context_->IASetInputLayout(layout_.Get());
    context_->IASetVertexBuffers(0, 1, vertices_.GetAddressOf(), &stride, &offset);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vs_draw_.Get(), nullptr, 0);
    context_->PSSetShader(ps_draw_.Get(), nullptr, 0);
    context_->Draw(static_cast<UINT>(triangles.size()), 0);
}

void D3d11Backend::clear(Rect rect, std::uint32_t rgba, std::uint32_t z, bool color, bool alpha, bool depth) {
    if (!color && !alpha && !depth) return;
    ClearConstants constants{};
    for (int i = 0; i < 4; ++i) constants.color[i] = static_cast<float>((rgba >> (8 * i)) & 0xFF) / 255.0f;
    // z / (2^24 - 1) as a float, written through SV_Depth to D24_UNORM. WARP gives every 24-bit
    // value back exactly (tested); hardware may convert float to UNORM24 with a 1 LSB
    // difference near 1.0, where a float has fewer than 24 fractional bits.
    constants.depth = static_cast<float>(static_cast<double>(z & 0xFFFFFF) / 16777215.0);
    context_->UpdateSubresource(clear_constants_.Get(), 0, nullptr, &constants, 0, 0);

    const D3D11_VIEWPORT vp{0, 0, static_cast<float>(kEfbWidth), static_cast<float>(kEfbHeight), 0, 1};
    context_->RSSetViewports(1, &vp);
    set_scissor(rect);
    context_->OMSetDepthStencilState(depth_state(depth, D3D11_COMPARISON_ALWAYS, depth), 0);
    context_->OMSetBlendState(write_mask_state(color, alpha), nullptr, 0xFFFFFFFF);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vs_clear_.Get(), nullptr, 0);
    context_->PSSetShader(ps_clear_.Get(), nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, clear_constants_.GetAddressOf());
    context_->Draw(3, 0);
}

void D3d11Backend::read_back(ID3D11Texture2D* source, ID3D11Texture2D* staging, Rect rect, std::span<std::uint32_t> out,
                             std::uint32_t mask) {
    if (rect.x < 0 || rect.y < 0 || rect.width <= 0 || rect.height <= 0 || rect.x + rect.width > kEfbWidth ||
        rect.y + rect.height > kEfbHeight) {
        throw BackendError("EFB read of " + std::to_string(rect.width) + "x" + std::to_string(rect.height) + " at (" +
                           std::to_string(rect.x) + ", " + std::to_string(rect.y) + ") is outside the EFB");
    }
    if (out.size() != static_cast<std::size_t>(rect.width) * static_cast<std::size_t>(rect.height)) {
        throw BackendError("EFB read of " + std::to_string(rect.width) + "x" + std::to_string(rect.height) + " into " +
                           std::to_string(out.size()) + " values");
    }
    context_->CopyResource(staging, source);
    D3D11_MAPPED_SUBRESOURCE mapped;
    check(context_->Map(staging, 0, D3D11_MAP_READ, 0, &mapped), "Map (EFB staging)");
    for (int y = 0; y < rect.height; ++y) {
        const auto* row = reinterpret_cast<const std::uint32_t*>(static_cast<const std::uint8_t*>(mapped.pData) +
                                                                 static_cast<std::size_t>(rect.y + y) * mapped.RowPitch);
        for (int x = 0; x < rect.width; ++x) {
            out[static_cast<std::size_t>(y) * static_cast<std::size_t>(rect.width) + static_cast<std::size_t>(x)] =
                row[rect.x + x] & mask;
        }
    }
    context_->Unmap(staging, 0);
}

void D3d11Backend::read_color(Rect rect, std::span<std::uint32_t> rgba) {
    read_back(color_.Get(), color_staging_.Get(), rect, rgba, 0xFFFFFFFFu);
}

void D3d11Backend::read_depth(Rect rect, std::span<std::uint32_t> z24) {
    // D24_UNORM_S8_UINT: the depth in bits 0-23, the stencil in 24-31.
    read_back(depth_.Get(), depth_staging_.Get(), rect, z24, 0x00FFFFFFu);
}

TextureHandle D3d11Backend::texture(const TextureKey&, int w, int h, std::span<const std::uint32_t> rgba8) {
    // Task 4 adds the cache by key; for now every call makes a texture.
    if (w <= 0 || h <= 0 || rgba8.size() != static_cast<std::size_t>(w) * static_cast<std::size_t>(h)) {
        throw BackendError("texture: " + std::to_string(rgba8.size()) + " texels for " + std::to_string(w) + "x" +
                           std::to_string(h));
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(w);
    desc.Height = static_cast<UINT>(h);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA data{rgba8.data(), static_cast<UINT>(w) * 4, 0};
    ComPtr<ID3D11Texture2D> tex;
    check(device_->CreateTexture2D(&desc, &data, &tex), "CreateTexture2D (texture)");
    textures_.push_back(std::move(tex));
    return TextureHandle{static_cast<std::uint32_t>(textures_.size())};
}

}  // namespace

std::unique_ptr<Backend> make_d3d11_backend(bool warp) { return std::make_unique<D3d11Backend>(warp); }

}  // namespace ezy::gc::gx
