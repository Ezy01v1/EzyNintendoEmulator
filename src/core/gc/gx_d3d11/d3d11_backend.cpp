#include "gc/gx_d3d11/d3d11_backend.hpp"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
// winuser.h's DrawState macro (DrawStateA/W) would rename gx::DrawState below.
#undef DrawState

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "gc/gx_d3d11/hlsl_gen.hpp"

namespace ezy::gc::gx {

namespace {
bool device_lost(long hr) { return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET; }
std::string hex32(long value) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%08X", static_cast<unsigned>(value));
    return text;
}
}  // namespace

std::string d3d11_error_message(const char* call, long hr, long removed_reason) {
    std::string message = std::string("Direct3D 11: ") + call + " failed with HRESULT " + hex32(hr);
    if (device_lost(hr)) message += " (the device was removed, reason " + hex32(removed_reason) + ")";
    return message;
}

namespace {

using Microsoft::WRL::ComPtr;

// Throws BackendError if `hr` failed; with the device, a lost device also gives its reason.
void check_hr(HRESULT hr, const char* call, ID3D11Device* device = nullptr) {
    if (FAILED(hr)) {
        const long reason = device != nullptr && device_lost(hr) ? device->GetDeviceRemovedReason() : 0;
        throw BackendError(d3d11_error_message(call, hr, reason));
    }
}

// The fixed shaders: the draw's vertex shader passes the clip-space position, both colour
// channels and the eight texture coordinates to the generated pixel shader (hlsl_gen.hpp); the
// clear is a full-screen triangle whose pixels are the clear colour and depth (scissored to the
// rectangle).
constexpr char kShaderSource[] = R"(
struct DrawIn {
    float4 pos : POSITION; float4 col0 : COLOR0; float4 col1 : COLOR1;
    float3 tex0 : TEXCOORD0; float3 tex1 : TEXCOORD1; float3 tex2 : TEXCOORD2; float3 tex3 : TEXCOORD3;
    float3 tex4 : TEXCOORD4; float3 tex5 : TEXCOORD5; float3 tex6 : TEXCOORD6; float3 tex7 : TEXCOORD7;
};
struct DrawOut {
    float4 pos : SV_Position; float4 col0 : COLOR0; float4 col1 : COLOR1;
    float3 tex0 : TEXCOORD0; float3 tex1 : TEXCOORD1; float3 tex2 : TEXCOORD2; float3 tex3 : TEXCOORD3;
    float3 tex4 : TEXCOORD4; float3 tex5 : TEXCOORD5; float3 tex6 : TEXCOORD6; float3 tex7 : TEXCOORD7;
};
DrawOut vs_draw(DrawIn v) {
    DrawOut o;
    o.pos = v.pos; o.col0 = v.col0; o.col1 = v.col1;
    o.tex0 = v.tex0; o.tex1 = v.tex1; o.tex2 = v.tex2; o.tex3 = v.tex3;
    o.tex4 = v.tex4; o.tex5 = v.tex5; o.tex6 = v.tex6; o.tex7 = v.tex7;
    return o;
}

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
        check_hr(hr, message.c_str());
    }
    return code;
}

struct ClearConstants {
    float color[4];
    float depth;
    float pad[3];
};

static_assert(sizeof(PixelConstants) == 448, "PixelConstants must match the pixel shader's constant buffer");

D3D11_TEXTURE_ADDRESS_MODE address_mode(TextureWrap wrap) {
    switch (wrap) {
        case TextureWrap::Clamp: return D3D11_TEXTURE_ADDRESS_CLAMP;
        case TextureWrap::Repeat: return D3D11_TEXTURE_ADDRESS_WRAP;
        case TextureWrap::Mirror: return D3D11_TEXTURE_ADDRESS_MIRROR;
    }
    throw BackendError("invalid GX texture wrap mode");
}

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

// GX blend factors (backend.hpp) as Direct3D factors. The source alpha is the pixel shader's
// second output (dual-source blending: the TEV's 8-bit alpha, Dolphin's ocol1); `Color` is the
// other side's colour, or its alpha in the alpha factors (draw_state already turned those into
// alpha factors; Direct3D allows no colour factor there).
D3D11_BLEND blend_factor(BlendFactor f, bool source, bool alpha) {
    switch (f) {
        case BlendFactor::Zero: return D3D11_BLEND_ZERO;
        case BlendFactor::One: return D3D11_BLEND_ONE;
        case BlendFactor::Color:
            if (alpha) return source ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_SRC1_ALPHA;
            return source ? D3D11_BLEND_DEST_COLOR : D3D11_BLEND_SRC_COLOR;
        case BlendFactor::InvColor:
            if (alpha) return source ? D3D11_BLEND_INV_DEST_ALPHA : D3D11_BLEND_INV_SRC1_ALPHA;
            return source ? D3D11_BLEND_INV_DEST_COLOR : D3D11_BLEND_INV_SRC_COLOR;
        case BlendFactor::SrcAlpha: return D3D11_BLEND_SRC1_ALPHA;
        case BlendFactor::InvSrcAlpha: return D3D11_BLEND_INV_SRC1_ALPHA;
        case BlendFactor::DstAlpha: return D3D11_BLEND_DEST_ALPHA;
        case BlendFactor::InvDstAlpha: return D3D11_BLEND_INV_DEST_ALPHA;
    }
    throw BackendError("invalid GX blend factor");
}

// BP 0x41's logic modes (BPMemory.h LogicOp order) as Direct3D 11.1 logic ops.
D3D11_LOGIC_OP logic_op(std::uint8_t mode) {
    static constexpr D3D11_LOGIC_OP kOps[16] = {
        D3D11_LOGIC_OP_CLEAR,        D3D11_LOGIC_OP_AND,         D3D11_LOGIC_OP_AND_REVERSE, D3D11_LOGIC_OP_COPY,
        D3D11_LOGIC_OP_AND_INVERTED, D3D11_LOGIC_OP_NOOP,        D3D11_LOGIC_OP_XOR,         D3D11_LOGIC_OP_OR,
        D3D11_LOGIC_OP_NOR,          D3D11_LOGIC_OP_EQUIV,       D3D11_LOGIC_OP_INVERT,      D3D11_LOGIC_OP_OR_REVERSE,
        D3D11_LOGIC_OP_COPY_INVERTED, D3D11_LOGIC_OP_OR_INVERTED, D3D11_LOGIC_OP_NAND,       D3D11_LOGIC_OP_SET};
    return kOps[mode & 15];
}

class D3d11Backend final : public Backend {
public:
    explicit D3d11Backend(bool warp);

    void draw(const DrawState& state, std::span<const ClipVertex> triangles) override;
    void clear(Rect rect, std::uint32_t rgba, std::uint32_t z, bool color, bool alpha, bool depth) override;
    void read_color(Rect rect, std::span<std::uint32_t> rgba) override;
    void read_depth(Rect rect, std::span<std::uint32_t> z24) override;
    TextureHandle texture(const TextureKey& key, int w, int h, std::span<const std::uint32_t> rgba8) override;
    void release_texture(TextureHandle handle) noexcept override;

private:
    ID3D11DepthStencilState* depth_state(bool enable, D3D11_COMPARISON_FUNC func, bool write);
    ID3D11BlendState* write_mask_state(bool color, bool alpha);
    ID3D11BlendState* blend_state(const BlendState& blend);
    ID3D11PixelShader* pixel_shader(const PixelShaderKey& key);
    ID3D11SamplerState* sampler_state(const TextureSampler& sampler);
    void set_scissor(Rect rect);
    // Copies `source` to `staging` and gives the rectangle's 32-bit texels, row by row.
    void read_back(ID3D11Texture2D* source, ID3D11Texture2D* staging, Rect rect, std::span<std::uint32_t> out,
                   std::uint32_t mask);

    // A failed HRESULT throws BackendError; a lost device's reason comes from device_.
    void check(HRESULT hr, const char* call) const { check_hr(hr, call, device_.Get()); }

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11Device1> device1_;  // null without the Direct3D 11.1 runtime
    bool logic_ops_ = false;         // D3D11_FEATURE_D3D11_OPTIONS OutputMergerLogicOp
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Texture2D> color_, depth_, color_staging_, depth_staging_;
    ComPtr<ID3D11RenderTargetView> rtv_, rtv_uint_;
    ComPtr<ID3D11DepthStencilView> dsv_;
    ComPtr<ID3D11VertexShader> vs_draw_, vs_clear_;
    ComPtr<ID3D11PixelShader> ps_clear_;
    ComPtr<ID3D11InputLayout> layout_;
    ComPtr<ID3D11Buffer> vertices_, clear_constants_, pixel_constants_;
    UINT vertex_capacity_ = 0;
    ComPtr<ID3D11RasterizerState> rasterizer_;
    std::map<std::tuple<bool, int, bool>, ComPtr<ID3D11DepthStencilState>> depth_states_;
    std::map<int, ComPtr<ID3D11BlendState>> blend_states_;
    std::map<std::uint32_t, ComPtr<ID3D11BlendState>> gx_blend_states_;
    std::unordered_map<PixelShaderKey, ComPtr<ID3D11PixelShader>> pixel_shaders_;
    std::vector<ComPtr<ID3D11ShaderResourceView>> textures_;
    std::map<TextureSampler, ComPtr<ID3D11SamplerState>> samplers_;
};

D3d11Backend::D3d11Backend(bool warp) {
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    check(D3D11CreateDevice(nullptr, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1,
                            D3D11_SDK_VERSION, &device_, nullptr, &context_),
          warp ? "D3D11CreateDevice (WARP)" : "D3D11CreateDevice (hardware)");
    if (SUCCEEDED(device_.As(&device1_))) {
        D3D11_FEATURE_DATA_D3D11_OPTIONS options{};
        logic_ops_ = SUCCEEDED(device_->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof options)) &&
                     options.OutputMergerLogicOp;
    }

    // The EFB. The colour is typeless so logic ops can write it as R8G8B8A8_UINT (Direct3D 11.1
    // logic ops need an integer target) and everything else as UNORM: the same bytes.
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = kEfbWidth;
    desc.Height = kEfbHeight;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    check(device_->CreateTexture2D(&desc, nullptr, &color_), "CreateTexture2D (EFB colour)");
    D3D11_RENDER_TARGET_VIEW_DESC rtv{};
    rtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    check(device_->CreateRenderTargetView(color_.Get(), &rtv, &rtv_), "CreateRenderTargetView (EFB)");
    rtv.Format = DXGI_FORMAT_R8G8B8A8_UINT;
    check(device_->CreateRenderTargetView(color_.Get(), &rtv, &rtv_uint_), "CreateRenderTargetView (EFB, UINT)");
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

    // Shaders. The draw's pixel shaders are generated per key (pixel_shader()).
    const auto vs_draw = compile("vs_draw", "vs_5_0");
    check(device_->CreateVertexShader(vs_draw->GetBufferPointer(), vs_draw->GetBufferSize(), nullptr, &vs_draw_),
          "CreateVertexShader (draw)");
    const auto vs_clear = compile("vs_clear", "vs_5_0");
    check(device_->CreateVertexShader(vs_clear->GetBufferPointer(), vs_clear->GetBufferSize(), nullptr, &vs_clear_),
          "CreateVertexShader (clear)");
    const auto ps_clear = compile("ps_clear", "ps_5_0");
    check(device_->CreatePixelShader(ps_clear->GetBufferPointer(), ps_clear->GetBufferSize(), nullptr, &ps_clear_),
          "CreatePixelShader (clear)");
    std::array<D3D11_INPUT_ELEMENT_DESC, 11> elements{};
    elements[0] = {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(ClipVertex, pos), D3D11_INPUT_PER_VERTEX_DATA, 0};
    for (UINT c = 0; c < 2; ++c) {
        elements[1 + c] = {"COLOR", c, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,
                           static_cast<UINT>(offsetof(ClipVertex, color) + c * sizeof(ClipVertex::color[0])),
                           D3D11_INPUT_PER_VERTEX_DATA, 0};
    }
    for (UINT t = 0; t < 8; ++t) {
        elements[3 + t] = {"TEXCOORD", t, DXGI_FORMAT_R32G32B32_FLOAT, 0,
                           static_cast<UINT>(offsetof(ClipVertex, tex) + t * sizeof(ClipVertex::tex[0])),
                           D3D11_INPUT_PER_VERTEX_DATA, 0};
    }
    check(device_->CreateInputLayout(elements.data(), static_cast<UINT>(elements.size()), vs_draw->GetBufferPointer(),
                                     vs_draw->GetBufferSize(), &layout_),
          "CreateInputLayout");

    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(ClearConstants);
    cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    check(device_->CreateBuffer(&cb, nullptr, &clear_constants_), "CreateBuffer (clear constants)");
    cb.ByteWidth = sizeof(PixelConstants);
    check(device_->CreateBuffer(&cb, nullptr, &pixel_constants_), "CreateBuffer (pixel constants)");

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

ID3D11BlendState* D3d11Backend::blend_state(const BlendState& b) {
    const auto f = [](BlendFactor x) { return static_cast<std::uint32_t>(x) & 7; };
    const std::uint32_t id = std::uint32_t{b.enable} | std::uint32_t{b.subtract} << 1 | std::uint32_t{b.subtract_alpha} << 2 |
                             f(b.src) << 3 | f(b.dst) << 6 | f(b.src_alpha) << 9 | f(b.dst_alpha) << 12 |
                             std::uint32_t{b.logic_op} << 15 | std::uint32_t{b.logic_mode & 15u} << 16 |
                             std::uint32_t{b.color_update} << 20 | std::uint32_t{b.alpha_update} << 21;
    auto& slot = gx_blend_states_[id];
    if (slot) return slot.Get();
    const UINT8 mask = static_cast<UINT8>(
        (b.color_update ? D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE : 0) |
        (b.alpha_update ? D3D11_COLOR_WRITE_ENABLE_ALPHA : 0));
    if (b.logic_op) {
        if (!logic_ops_) throw BackendError("Direct3D 11: this device has no output-merger logic ops (GX BP 0x41 logic op)");
        D3D11_BLEND_DESC1 desc{};
        auto& rt = desc.RenderTarget[0];
        rt.BlendEnable = FALSE;
        rt.LogicOpEnable = TRUE;
        rt.SrcBlend = rt.SrcBlendAlpha = D3D11_BLEND_ONE;
        rt.DestBlend = rt.DestBlendAlpha = D3D11_BLEND_ZERO;
        rt.BlendOp = rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        rt.LogicOp = logic_op(b.logic_mode);
        rt.RenderTargetWriteMask = mask;
        ComPtr<ID3D11BlendState1> state;
        check(device1_->CreateBlendState1(&desc, &state), "CreateBlendState1 (logic op)");
        slot = state;
        return slot.Get();
    }
    D3D11_BLEND_DESC desc{};
    auto& rt = desc.RenderTarget[0];
    rt.BlendEnable = b.enable ? TRUE : FALSE;
    rt.SrcBlend = blend_factor(b.src, true, false);
    rt.DestBlend = blend_factor(b.dst, false, false);
    rt.BlendOp = b.subtract ? D3D11_BLEND_OP_REV_SUBTRACT : D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = blend_factor(b.src_alpha, true, true);
    rt.DestBlendAlpha = blend_factor(b.dst_alpha, false, true);
    rt.BlendOpAlpha = b.subtract_alpha ? D3D11_BLEND_OP_REV_SUBTRACT : D3D11_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = mask;
    check(device_->CreateBlendState(&desc, &slot), "CreateBlendState (GX blend)");
    return slot.Get();
}

ID3D11PixelShader* D3d11Backend::pixel_shader(const PixelShaderKey& key) {
    auto& slot = pixel_shaders_[key];
    if (!slot) {
        try {
            const auto code = d3d11::compile_pixel_shader(d3d11::generate_pixel_shader(key));
            check(device_->CreatePixelShader(code.data(), code.size(), nullptr, &slot), "CreatePixelShader (GX TEV)");
        } catch (...) {
            pixel_shaders_.erase(key);
            throw;
        }
    }
    return slot.Get();
}

void D3d11Backend::set_scissor(Rect rect) {
    const D3D11_RECT r{rect.x, rect.y, rect.x + rect.width, rect.y + rect.height};
    context_->RSSetScissorRects(1, &r);
}

ID3D11SamplerState* D3d11Backend::sampler_state(const TextureSampler& sampler) {
    auto& slot = samplers_[sampler];
    if (!slot) {
        D3D11_SAMPLER_DESC desc{};
        const auto min = sampler.min_linear ? D3D11_FILTER_TYPE_LINEAR : D3D11_FILTER_TYPE_POINT;
        const auto mag = sampler.mag_linear ? D3D11_FILTER_TYPE_LINEAR : D3D11_FILTER_TYPE_POINT;
        const auto mip = sampler.mip_linear ? D3D11_FILTER_TYPE_LINEAR : D3D11_FILTER_TYPE_POINT;
        desc.Filter = D3D11_ENCODE_BASIC_FILTER(min, mag, mip, D3D11_FILTER_REDUCTION_TYPE_STANDARD);
        desc.AddressU = address_mode(sampler.s);
        desc.AddressV = address_mode(sampler.t);
        desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        desc.MipLODBias = static_cast<float>(sampler.lod_bias) / 32.0f;
        desc.MinLOD = static_cast<float>(sampler.min_lod) / 16.0f;
        desc.MaxLOD = static_cast<float>(sampler.max_lod) / 16.0f;
        desc.MaxAnisotropy = 1;
        desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
        check(device_->CreateSamplerState(&desc, &slot), "CreateSamplerState");
    }
    return slot.Get();
}

void D3d11Backend::draw(const DrawState& state, std::span<const ClipVertex> triangles) {
    if (triangles.size() % 3 != 0) {
        throw BackendError("draw: " + std::to_string(triangles.size()) + " vertices are not whole triangles");
    }
    // Nothing can be drawn into an empty viewport or scissor (Direct3D needs a viewport of
    // positive size; draw_state gives an empty scissor when the GX one covers no pixel).
    if (triangles.empty() || state.viewport.width <= 0 || state.viewport.height <= 0 || state.scissor.width <= 0 ||
        state.scissor.height <= 0) {
        return;
    }
    if (state.pixel.logic_op != state.blend.logic_op) {
        throw BackendError("draw: the pixel shader's logic-op output and the blend state's logic op disagree");
    }

    // The textures the shader reads, by texture map: those the stages sample and those the
    // indirect stages in use read.
    std::array<ID3D11ShaderResourceView*, 8> views{};
    std::array<ID3D11SamplerState*, 8> samplers{};
    const auto bind = [&](unsigned map, const std::string& reader) {
        map &= 7u;
        if (views[map]) return;
        const auto id = state.textures[map].id;
        if (id == 0 || id > textures_.size() || !textures_[id - 1]) {
            throw BackendError("draw: " + reader + " samples texture map " + std::to_string(map) + ", which has no texture");
        }
        views[map] = textures_[id - 1].Get();
        samplers[map] = sampler_state(state.samplers[map]);
    };
    for (unsigned n = 0; n < state.pixel.stages && n < state.pixel.stage.size(); ++n) {
        const TevStageKey& stage = state.pixel.stage[n];
        if (stage.texture && state.pixel.texgens != 0) bind(stage.texmap, "TEV stage " + std::to_string(n));
    }
    for (unsigned i = 0; i < state.pixel.ind_stages && i < state.pixel.indirect.size(); ++i) {
        if (state.pixel.indirect[i].used) bind(state.pixel.indirect[i].texmap, "indirect stage " + std::to_string(i));
    }
    ID3D11PixelShader* const ps = pixel_shader(state.pixel);
    ID3D11BlendState* const blend = blend_state(state.blend);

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
    context_->UpdateSubresource(pixel_constants_.Get(), 0, nullptr, &state.constants, 0, 0);

    const D3D11_VIEWPORT vp{state.viewport.x,     state.viewport.y,         state.viewport.width,
                            state.viewport.height, state.viewport.min_depth, state.viewport.max_depth};
    context_->RSSetViewports(1, &vp);
    set_scissor(state.scissor);
    context_->OMSetRenderTargets(1, state.blend.logic_op ? rtv_uint_.GetAddressOf() : rtv_.GetAddressOf(), dsv_.Get());
    context_->OMSetDepthStencilState(depth_state(state.depth.enable, comparison(state.depth.func), state.depth.update), 0);
    context_->OMSetBlendState(blend, nullptr, 0xFFFFFFFF);
    context_->PSSetShaderResources(0, 8, views.data());
    context_->PSSetSamplers(0, 8, samplers.data());
    context_->PSSetConstantBuffers(0, 1, pixel_constants_.GetAddressOf());
    const UINT stride = sizeof(ClipVertex), offset = 0;
    context_->IASetInputLayout(layout_.Get());
    context_->IASetVertexBuffers(0, 1, vertices_.GetAddressOf(), &stride, &offset);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vs_draw_.Get(), nullptr, 0);
    context_->PSSetShader(ps, nullptr, 0);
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
    context_->OMSetRenderTargets(1, rtv_.GetAddressOf(), dsv_.Get());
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

TextureHandle D3d11Backend::texture(const TextureKey& key, int w, int h, std::span<const std::uint32_t> rgba8) {
    const auto max_mips = static_cast<unsigned>(std::bit_width(static_cast<unsigned>(std::max(w, h))));
    if (w <= 0 || h <= 0 || std::max(w, h) > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        key.levels == 0 || key.levels > max_mips) {
        throw BackendError("texture: invalid dimensions or mip count");
    }
    std::array<D3D11_SUBRESOURCE_DATA, D3D11_REQ_MIP_LEVELS> data{};
    std::size_t offset = 0;
    for (unsigned level = 0; level < key.levels; ++level) {
        const auto width = static_cast<UINT>(std::max(1, w >> level));
        const auto height = static_cast<UINT>(std::max(1, h >> level));
        const auto size = std::size_t{width} * height;
        if (offset + size > rgba8.size()) throw BackendError("texture: incomplete RGBA8 mip level");
        data[level] = {rgba8.data() + offset, width * 4, 0};
        offset += size;
    }
    if (offset != rgba8.size()) throw BackendError("texture: extra RGBA8 texels");
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(w);
    desc.Height = static_cast<UINT>(h);
    desc.MipLevels = key.levels;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> tex;
    check(device_->CreateTexture2D(&desc, data.data(), &tex), "CreateTexture2D (texture)");
    ComPtr<ID3D11ShaderResourceView> view;
    check(device_->CreateShaderResourceView(tex.Get(), nullptr, &view), "CreateShaderResourceView (texture)");
    const auto slot = std::ranges::find_if(textures_, [](const auto& item) { return !item; });
    if (slot != textures_.end()) {
        *slot = std::move(view);
        return TextureHandle{static_cast<std::uint32_t>(slot - textures_.begin() + 1)};
    }
    textures_.push_back(std::move(view));
    return TextureHandle{static_cast<std::uint32_t>(textures_.size())};
}

void D3d11Backend::release_texture(TextureHandle handle) noexcept {
    if (handle.id > 0 && handle.id <= textures_.size()) textures_[handle.id - 1].Reset();
}

}  // namespace

std::unique_ptr<Backend> make_d3d11_backend(bool warp) { return std::make_unique<D3d11Backend>(warp); }

}  // namespace ezy::gc::gx
