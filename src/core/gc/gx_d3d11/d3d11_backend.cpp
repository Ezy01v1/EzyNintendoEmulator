#include "gc/gx_d3d11/d3d11_backend.hpp"

#include "gc/gx/texture_pack.hpp"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
// winuser.h's DrawState macro (DrawStateA/W) would rename gx::DrawState below.
#undef DrawState

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "gc/gx/efb_copy.hpp"
#include "gc/gx/efb_encode.hpp"
#include "gc/gx_d3d11/hlsl_gen.hpp"
#include "gc/gx_d3d11/shader_cache.hpp"
#include "gc/gx_d3d11/shader_compiler.hpp"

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

// The EFB in the console's size, from one of `clear_color.x` times that: the pixel in the middle.
Texture2D<float4> big_color : register(t2);
Texture2D<float> big_depth : register(t3);
ClearOut ps_down(float4 pos : SV_Position) {
    int scale = (int)clear_color.x;
    int3 p = int3(int2(pos.xy) * scale + scale / 2, 0);
    ClearOut o;
    o.color = big_color.Load(p);
    o.depth = big_depth.Load(p);
    return o;
}

// Use integer loads and the same channel table as write_xfb_copy. The luma
// denominator is odd, and the chroma numerators are even, so neither can tie.
// The final UNORM rounding maps 128 to 128 (even) and subtracts one above it.
Texture2D<uint4> efb : register(t0);
RWTexture2D<uint> packed_xfb : register(u0);
cbuffer CopyParams : register(b1) {
    uint2 origin;
    uint2 extent;
    uint4 levels[64];
};
uint level_at(uint c) { return levels[c >> 2][c & 3]; }
int3 rgb_at(uint2 p) {
    uint3 c = efb.Load(int3(p, 0)).rgb;
    return int3(level_at(c.r), level_at(c.g), level_at(c.b));
}
uint encode_byte(uint x) { return x > 128 ? x - 1 : x; }
uint luma(int3 c) { return encode_byte((66*c.r + 129*c.g + 25*c.b + 127)/255 + 16); }
[numthreads(16, 8, 1)]
void cs_xfb(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= extent)) return;
    uint2 p = origin + uint2(2 * id.x, id.y);
    int3 a = rgb_at(p), b = rgb_at(p + uint2(1, 0)), s = a + b;
    uint u = encode_byte((128*510 + 255 - 38*s.r - 74*s.g + 112*s.b)/510);
    uint v = encode_byte((128*510 + 255 + 112*s.r - 94*s.g - 18*s.b)/510);
    packed_xfb[id.xy] = luma(a) | (u << 8) | (luma(b) << 16) | (v << 24);
}

// sample_texture_copy (efb_encode.hpp) in the same integer steps. Hardware may keep a
// drawn depth as an unquantized float, which a copy to a staging texture converts to 24 bits.
// Multiplying by 2^24 - 1 in a float would round twice, so scale by 2^24 (exact) and subtract d.
Texture2D<float> efb_depth : register(t1);
RWTexture2D<uint> texels : register(u0);
cbuffer TextureCopyParams : register(b2) {
    int2 tc_origin; uint2 tc_size;
    int2 tc_rows; uint tc_format; uint tc_half;
    uint3 tc_filter; uint tc_intensity;
    int tc_right; int tc_line; int2 tc_pad;  // the last column; how far the filter's lines are
    uint4 tc_gamma[64];
};
uint depth24(float d) {
    float scaled = d * 16777216.0, whole = floor(scaled), rest = (scaled - whole) - d;
    return (uint)((int)whole + (rest >= 0.5 ? 1 : rest < -0.5 ? -1 : 0));
}
int2 efb_at(int x, int y) { return int2(clamp(x, 0, tc_right), clamp(y, tc_rows.x, tc_rows.y)); }
uint4 sample_efb(int tx, int ty) {
    int s = tc_half ? 2 : 1;
    int x = tc_origin.x + s * tx, y = tc_origin.y + s * ty + s - 1;
    if (tc_format == 3) {
        uint z = depth24(efb_depth.Load(int3(efb_at(x + s - 1, y), 0)));
        return uint4(z >> 16, (z >> 8) & 255, z & 255, 255);
    }
    uint4 c = efb.Load(int3(efb_at(x, y), 0));
    if (tc_half) {
        c += efb.Load(int3(efb_at(x + 1, y), 0)) + efb.Load(int3(efb_at(x, y - 1), 0)) +
             efb.Load(int3(efb_at(x + 1, y - 1), 0));
        if (tc_format != 0) c += 1 + ((c >> 2) & 1);  // to even; RGB8 truncates
        c >>= 2;
    }
    if (tc_format == 1) return (c & 0xFC) | (c >> 6);
    if (tc_format == 2) return uint4((c.r & 0xF8) | (c.r >> 5), (c.g & 0xFC) | (c.g >> 6), (c.b & 0xF8) | (c.b >> 5), 255);
    return uint4(c.rgb, 255);
}
uint gamma_at(uint c) { return tc_gamma[c >> 2][c & 3]; }
[numthreads(8, 8, 1)]
void cs_texture(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= tc_size)) return;
    int2 p = int2(id.xy);
    uint4 row = sample_efb(p.x, p.y);
    uint3 c = row.rgb * tc_filter.y;
    if (tc_filter.x) c += sample_efb(p.x, p.y - tc_line).rgb * tc_filter.x;
    if (tc_filter.z) c += sample_efb(p.x, p.y + tc_line).rgb * tc_filter.z;
    c = min((c >> 6) & 0x1FF, 255);
    c = uint3(gamma_at(c.r), gamma_at(c.g), gamma_at(c.b));
    if (tc_intensity) {
        int3 i = int3(c);
        uint3 v = uint3(66*i.r + 129*i.g + 25*i.b + 4096, -38*i.r - 74*i.g + 112*i.b + 32768,
                        112*i.r - 94*i.g - 18*i.b + 32768);
        c = (v >> 8) + ((v >> 7) & 1);
    }
    texels[id.xy] = c.r | (c.g << 8) | (c.b << 16) | (row.a << 24);
}

// decode_texture(encode_efb_copy(texel)) without the bytes in between. `value` is the texel's
// 8 or 16 bits as the encoder stores them, big-endian.
Texture2D<uint> copied : register(t0);
RWTexture2D<uint> decoded : register(u0);
cbuffer DecodeParams : register(b3) { uint2 dc_size; uint dc_copy; uint dc_texture; uint2 dc_at; };
uint grey(uint i, uint a) { return i | (i << 8) | (i << 16) | (a << 24); }
uint x4(uint v) { return v * 17; }
uint x5(uint v) { return (v << 3) | (v >> 2); }
uint x6(uint v) { return (v << 2) | (v >> 4); }
uint x3(uint v) { return (v << 5) | (v << 2) | (v >> 1); }
[numthreads(8, 8, 1)]
void cs_decode(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= dc_size)) return;
    uint t = copied.Load(int3(id.xy, 0));
    uint r = t & 255, g = (t >> 8) & 255, b = (t >> 16) & 255, a = t >> 24, v = 0;
    switch (dc_copy) {  // EfbCopyFormat
        case 0: v = r >> 4; break;
        case 2: v = (a & 0xF0) | (r >> 4); break;
        case 3: v = (a << 8) | r; break;
        case 4: v = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3); break;
        case 5: v = a > 223 ? 0x8000 | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3)
                            : ((a >> 5) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4); break;
        case 7: v = a; break;
        case 9: v = g; break;
        case 10: v = b; break;
        case 11: v = (g << 8) | r; break;
        case 12: v = (b << 8) | g; break;
        default: v = r; break;  // R8_0x1, R8
    }
    uint o = t;  // RGBA8
    switch (dc_texture) {  // TextureFormat
        case 0: o = grey(x4(v), x4(v)); break;
        case 1: o = grey(v, v); break;
        case 2: o = grey(x4(v & 15), x4(v >> 4)); break;
        case 3: o = grey(v & 255, v >> 8); break;
        case 4: o = x5(v >> 11) | (x6((v >> 5) & 63) << 8) | (x5(v & 31) << 16) | 0xFF000000; break;
        case 5: o = (v & 0x8000) ? x5((v >> 10) & 31) | (x5((v >> 5) & 31) << 8) | (x5(v & 31) << 16) | 0xFF000000
                                 : x4((v >> 8) & 15) | (x4((v >> 4) & 15) << 8) | (x4(v & 15) << 16) | (x3(v >> 12) << 24); break;
    }
    decoded[dc_at + id.xy] = o;
}

// Vi::xfb_image's picture: yuv_to_argb in the same integers.
RWTexture2D<unorm float4> shown : register(u0);
cbuffer ShowParams : register(b4) { uint2 sh_size; uint2 sh_pad; };
float4 rgb_of(int y, int u, int v) {
    int c = 298 * (y - 16) + 128, d = u - 128, e = v - 128;
    int3 rgb = clamp(int3(c + 409 * e, c - 100 * d - 208 * e, c + 516 * d) >> 8, 0, 255);
    return float4(float3(rgb) / 255.0, 1);
}
// An XFB copy's picture straight from the larger EFB, without the YUV in between.
[numthreads(8, 8, 1)]
void cs_show_efb(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= extent)) return;
    shown[id.xy] = float4(float3(rgb_at(origin + id.xy)) / 255.0, 1);
}
[numthreads(8, 8, 1)]
void cs_show(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= sh_size)) return;
    uint t = copied.Load(int3(id.xy, 0));
    int u = (t >> 8) & 255, v = t >> 24;
    shown[uint2(2 * id.x, id.y)] = rgb_of(t & 255, u, v);
    shown[uint2(2 * id.x + 1, id.y)] = rgb_of((t >> 16) & 255, u, v);
}
)";

struct CopyParams {
    UINT x, y, pairs, height;
    std::array<std::uint32_t, 256> levels;
};

struct TextureCopyParams {
    INT x, y;
    UINT width, height;
    INT top, bottom;
    UINT efb_format, half;
    UINT filter[3], intensity;
    INT right = kEfbWidth - 1, line = 1, pad[2]{};
    std::array<std::uint32_t, 256> gamma;
};
struct DecodeParams {
    UINT width, height, copy, texture;
    UINT x = 0, y = 0;  // where in the target
    UINT unused[2]{};
};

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

static_assert(sizeof(PixelConstants) == 496, "PixelConstants must match the pixel shader's constant buffer");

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
    D3d11Backend(bool warp, bool anisotropic, const std::filesystem::path& shader_cache, int scale, PixelShaders shaders);

    void draw(const DrawState& state, std::span<const ClipVertex> triangles) override;
    void draw_indexed(const DrawState& state, std::span<const ClipVertex> vertices,
                      std::span<const std::uint32_t> indices) override;
    void draw_packed(const DrawState& state, std::span<const std::uint8_t> vertices,
                     std::span<const std::uint32_t> indices) override;
    void clear(Rect rect, std::uint32_t rgba, std::uint32_t z, bool color, bool alpha, bool depth) override;
    void read_color(Rect rect, std::span<std::uint32_t> rgba) override;
    bool read_xfb(Rect rect, std::span<std::uint8_t> dst, std::uint32_t stride,
                  float scale, float gamma, std::uint32_t filter_sum) override;
    void read_depth(Rect rect, std::span<std::uint32_t> z24) override;
    std::span<const std::uint32_t> read_texture_pixels(Rect rect, bool depth,
                                                       std::span<std::uint32_t> scratch) override {
        return read_back(rect, scratch, depth, true);
    }
    bool queues_calls() const override { return true; }
    void prefetch_copy(std::uint32_t ticket) override;
    std::uint32_t begin_xfb_copy(Rect rect, float gamma, std::uint32_t filter_sum) override;
    std::uint32_t begin_texture_copy(const TextureCopy& copy, Rect src) override;
    bool fetch_pixel(int x, int y, bool depth, std::shared_ptr<std::atomic<std::uint64_t>> out) override;
    [[nodiscard]] bool copy_fetched(std::uint32_t ticket) const override {
        const auto& slot = copies_[ticket - 1];
        return !slot.fetching && slot.serial && slot.small_ready.load(std::memory_order_acquire) == slot.serial;
    }
    void read_copy(std::uint32_t ticket, std::span<std::uint32_t> out) override;
    TextureHandle copy_texture(std::uint32_t ticket, EfbCopyFormat copy, TextureFormat format, int w, int h) override;
    SharedPicture show_copy(std::uint32_t ticket, int height) override;
    TextureHandle compose_texture(std::span<const CopyPart> parts, EfbCopyFormat copy, TextureFormat format, int w, int h,
                                  unsigned levels, TextureHandle base = {}) override;
    void release_copy(std::uint32_t ticket) noexcept override;
    TextureHandle texture(const TextureKey& key, int w, int h, std::span<const std::uint32_t> rgba8) override;
    void release_texture(TextureHandle handle) noexcept override;
    std::shared_ptr<void> make_pack_texture(const PackPicture& picture) override;
    [[nodiscard]] std::size_t pack_budget() const override;
    TextureHandle add_pack_texture(const std::shared_ptr<void>& made) override;

private:
    // With a drawing thread, it owns the context and everything not said to be the producer's.
    void clear_now(Rect rect, std::uint32_t rgba, std::uint32_t z, bool color, bool alpha, bool depth);
    ID3D11DepthStencilState* depth_state(bool enable, D3D11_COMPARISON_FUNC func, bool write);
    ID3D11BlendState* write_mask_state(bool color, bool alpha);
    ID3D11BlendState* blend_state(const BlendState& blend);
    ID3D11PixelShader* pixel_shader(const PixelShaderKey& key, const PixelConstants& constants);
    // A shader by its HLSL: from an earlier run, or null.
    ID3D11PixelShader* cached_shader(const d3d11::ShaderCache::Key& id) const;
    ComPtr<ID3D11PixelShader> compile_now(const std::string& hlsl, const d3d11::ShaderCache::Key& id);
    ID3D11PixelShader* general_shader(const PixelShaderKey& key, const PixelConstants& constants);
    void prepare_general_shaders();
    ID3D11SamplerState* sampler_state(const TextureSampler& sampler);
    void set_scissor(Rect rect);
    // Reads the rectangle's 32-bit texels through the corresponding staging texture.
    std::span<const std::uint32_t> read_back(Rect rect, std::span<std::uint32_t> out, bool depth,
                                              bool allow_view = false);
    std::span<const std::uint32_t> read_back_now(Rect rect, std::span<std::uint32_t> out, bool depth, bool allow_view);
    bool read_xfb_now(Rect rect, std::span<std::uint8_t> dst, std::uint32_t stride, float scale, float gamma,
                      std::uint32_t filter_sum);
    // Has the drawing thread do it, after all that was queued, and waits. The context is that
    // thread's alone: with the queue empty, somebody else may fill it again at any time.
    template <typename Fn>
    void draw_thread(Fn&& fn) {
        // A bad request is the caller's to know about, not a failure of the queue.
        std::exception_ptr failure;
        const auto number = post([&] {
            try {
                fn();
            } catch (...) {
                failure = std::current_exception();
            }
        });
        if (number) wait(number);
        if (failure) std::rethrow_exception(failure);
    }

    // A failed HRESULT throws BackendError; a lost device's reason comes from device_.
    void check(HRESULT hr, const char* call) const { check_hr(hr, call, device_.Get()); }

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11Device1> device1_;  // null without the Direct3D 11.1 runtime
    bool logic_ops_ = false;         // D3D11_FEATURE_D3D11_OPTIONS OutputMergerLogicOp
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Texture2D> color_, depth_, color_staging_, depth_staging_;
    ComPtr<ID3D11RenderTargetView> rtv_, rtv_uint_;
    // With a scale, what is drawn into, and rtv_, rtv_uint_ and dsv_ are its views; color_ and
    // depth_ then follow it only when they are read (bring_down()).
    const int scale_;
    ComPtr<ID3D11Texture2D> big_color_, big_depth_;
    ComPtr<ID3D11ShaderResourceView> big_color_view_, big_depth_view_;  // integers, for the copies
    ComPtr<ID3D11ShaderResourceView> big_color_unorm_;
    ComPtr<ID3D11RenderTargetView> small_rtv_;
    ComPtr<ID3D11DepthStencilView> small_dsv_;
    ComPtr<ID3D11PixelShader> ps_down_;
    bool drawn_ = false;  // since the last bring_down()
    void bring_down();
    ComPtr<ID3D11ComputeShader> cs_xfb_;
    ComPtr<ID3D11ShaderResourceView> color_view_;
    ComPtr<ID3D11UnorderedAccessView> xfb_view_;
    ComPtr<ID3D11Texture2D> xfb_, xfb_staging_;
    ComPtr<ID3D11Buffer> copy_params_;
    std::vector<UINT> xfb_rows_;
    // In texels: copies up to the first are for the game and never larger, and those up to the
    // second are fetched as they are made.
    static constexpr std::size_t kSmallCopy = 64, kFetchedCopy = 1024;
    // A deferred copy: its image, the staging texture it was copied to as it was made, and the
    // decoded texture, if a draw asked for it. Free slots are reused by size; a slot's texture
    // keeps its handle.
    // The slots are the producer's. Work on the drawing thread reads only the interfaces of a
    // slot that never change, or takes its own references. Slots never move.
    struct CopySlot {
        UINT width = 0, height = 0;
        bool used = false;
        std::uint64_t fetched = 0;  // the queued read into `pixels`
        bool fetching = false;
        std::vector<std::uint32_t> pixels;
        // Small copies are read soon after: the drawing thread fetches them in passing.
        std::uint64_t serial = 0;
        std::vector<std::uint32_t> few;
        std::atomic<std::uint64_t> small_ready{0};  // the serial of what `few` holds
        std::uint64_t shown = 0;    // the queued decoding to `picture`
        bool picture_queued = false;
        SharedPicture picture{};
        ComPtr<ID3D11UnorderedAccessView> picture_target;
        ComPtr<IDXGIKeyedMutex> picture_lock;
        ComPtr<ID3D11Texture2D> image, staging;
        ComPtr<ID3D11ShaderResourceView> image_view;
        ComPtr<ID3D11UnorderedAccessView> image_target;
        // With a scale, a texture copy also in the larger size, and which sizes the last one made.
        ComPtr<ID3D11ShaderResourceView> big_view;
        ComPtr<ID3D11UnorderedAccessView> big_target;
        bool big = false, texture_big = false;
        int picture_scale = 1;
        int texture_width = 0, texture_height = 0;
        ComPtr<ID3D11UnorderedAccessView> texture_target;
        TextureHandle texture{};
    };
    std::deque<CopySlot> copies_;
    // The textures made of several copies, reused by size as the slots are.
    struct ComposedTexture {
        int width = 0, height = 0;  // with the scale
        unsigned levels = 0;
        bool used = false;
        ComPtr<ID3D11ShaderResourceView> view;
        std::vector<ComPtr<ID3D11UnorderedAccessView>> targets;  // by level
        TextureHandle texture{};
    };
    std::vector<ComposedTexture> composed_;
    void decode(const DecodeParams& params, const ComPtr<ID3D11ShaderResourceView>& source,
                const ComPtr<ID3D11UnorderedAccessView>& target);
    std::uint64_t copy_serial_ = 0;
    struct SmallFetch {
        CopySlot* slot;
        std::uint64_t serial;
    };
    std::deque<SmallFetch> small_fetches_;  // the drawing thread's, oldest first
    bool flush_small_ = false;
    void poll_small_copies();
    // Pixels on their way to fetch_pixel()'s callers, the drawing thread's. The textures are kept.
    struct PixelFetch {
        ComPtr<ID3D11Texture2D> staging;
        UINT x = 0, y = 0;
        bool depth = false;
        std::shared_ptr<std::atomic<std::uint64_t>> out;  // null: free
    };
    std::vector<PixelFetch> pixel_fetches_;
    std::size_t pixels_coming_ = 0;
    void poll_pixels();
    ComPtr<ID3D11ComputeShader> cs_texture_, cs_decode_;
    ComPtr<ID3D11ShaderResourceView> depth_view_;
    ComPtr<ID3D11Buffer> texture_copy_params_, decode_params_;
    ComPtr<ID3D11ComputeShader> cs_show_, cs_show_efb_;
    ComPtr<ID3D11Buffer> show_params_;
    bool share_ = false;  // somebody shows XFB copies: decode them as they are made
    int shown_height_ = 0;  // of the last picture asked for
    bool share_picture(CopySlot& slot, int height, int scale);
    void queue_picture(CopySlot& slot);
    void queue_big_picture(CopySlot& slot, CopyParams params);
    void read_slot(ID3D11Texture2D* staging, UINT width, UINT height, std::span<std::uint32_t> out);
    std::uint32_t copy_slot(UINT width, UINT height);
    CopySlot& used_slot(std::uint32_t ticket);
    TextureHandle add_view(ComPtr<ID3D11ShaderResourceView> view);
    void dispatch(ID3D11ComputeShader* shader, UINT groups_x, UINT groups_y,
                  std::array<ID3D11ShaderResourceView*, 2> sources, ID3D11UnorderedAccessView* target);
    ComPtr<ID3D11DepthStencilView> dsv_;
    ComPtr<ID3D11VertexShader> vs_draw_, vs_clear_;
    ComPtr<ID3D11PixelShader> ps_clear_;
    // By how many texture coordinates a vertex has here: only those the pixel shader reads. The
    // others come from no_coords_, zeros.
    std::array<ComPtr<ID3D11InputLayout>, 9> layouts_;
    ComPtr<ID3D11Buffer> no_coords_, clear_constants_, pixel_constants_;
    // Filled front to back, then again from the front in new storage. In bytes.
    struct Stream {
        ComPtr<ID3D11Buffer> buffer;
        UINT capacity = 0, cursor = 0;
        [[nodiscard]] bool fits(UINT bytes) const { return bytes <= capacity - cursor; }
    };
    Stream vertices_, indices_;
    template <typename Fill>
    void draw_vertices(const DrawState& state, std::size_t bytes, std::span<const std::uint32_t> indices, Fill fill);
    template <typename Fill> UINT append(Stream& stream, UINT bytes, UINT bind, Fill fill);
    std::vector<std::uint32_t> sequence_;  // 0, 1, 2...
    DrawState pending_state_{};
    UINT pending_indices_ = 0, pending_first_index_ = 0, pending_first_vertex_ = 0;  // the last in bytes

    // Only the raw EFB is cached. Every copy still applies its own filter,
    // format, stride and guest destination. Cleared on any raster write.
    struct ReadPattern {
        Rect first;
        bool depth{};
        std::array<Rect, 2> areas{};
    };
    struct Snapshot {
        Rect staged{}, available{};
        std::vector<std::uint32_t> pixels;
    };
    std::array<Snapshot, 2> snapshots_;
    std::array<ReadPattern, 8> recent_reads_{};
    std::size_t next_read_ = 0;
    ReadPattern* current_read_ = nullptr;
    void invalidate_snapshots() noexcept {
        current_read_ = nullptr;
        for (auto& image : snapshots_) image.available = image.staged = {};
    }
    void stage_pixels(bool depth, Rect area);

    // The input assembler still points to the first vertex in this contiguous range.
    void submit() noexcept {
        if (!pending_indices_) return;
        ScopedTimer timer(profile, &Profile::submit);
        invalidate_snapshots();
        drawn_ = true;
        context_->DrawIndexed(pending_indices_, pending_first_index_, 0);
        pending_indices_ = 0;
    }
    PixelConstants last_constants_{};
    bool constants_uploaded_ = false;
    ComPtr<ID3D11RasterizerState> rasterizer_;
    std::map<std::tuple<bool, int, bool>, ComPtr<ID3D11DepthStencilState>> depth_states_;
    std::map<int, ComPtr<ID3D11BlendState>> blend_states_;
    std::map<std::uint32_t, ComPtr<ID3D11BlendState>> gx_blend_states_;
    struct KeyShader {
        ComPtr<ID3D11PixelShader> shader;
        std::shared_ptr<const d3d11::ShaderCompiler::Job> job;  // compiling it, while there is no shader
        d3d11::ShaderCache::Key id{};
    };
    // Whether the slot has its shader, taking it from a job that is done. Throws what the compiler did.
    bool take(KeyShader& slot);
    const PixelShaders shaders_;
    std::unordered_map<PixelShaderKey, KeyShader> pixel_shaders_;
    std::array<KeyShader, 4> general_shaders_;  // by GeneralVariant: logic_op + 2 * early_z
    ComPtr<ID3D11Buffer> general_constants_;
    std::optional<d3d11::ShaderCache> shader_cache_;
    std::map<d3d11::ShaderCache::Key, ComPtr<ID3D11PixelShader>> cached_shaders_;  // from earlier runs
    std::vector<ComPtr<ID3D11ShaderResourceView>> textures_;
    std::vector<bool> texture_used_;  // the producer's
    const bool anisotropic_;
    std::map<TextureSampler, ComPtr<ID3D11SamplerState>> samplers_;
    std::optional<d3d11::ShaderCompiler> compiler_;  // the last: its threads use the device
};

D3d11Backend::D3d11Backend(bool warp, bool anisotropic, const std::filesystem::path& shader_cache, int scale,
                           PixelShaders shaders)
    : scale_(std::clamp(scale, 1, 4)), shaders_(shaders), anisotropic_(anisotropic) {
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
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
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

    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_R8G8B8A8_UINT;
    view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    view.Texture2D.MipLevels = 1;
    check(device_->CreateShaderResourceView(color_.Get(), &view, &color_view_), "CreateShaderResourceView (EFB)");
    auto packed = desc;
    packed.Width /= 2;
    packed.Format = DXGI_FORMAT_R32_UINT;
    check(device_->CreateTexture2D(&packed, nullptr, &xfb_staging_), "CreateTexture2D (XFB staging)");
    packed.Usage = D3D11_USAGE_DEFAULT;
    packed.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    packed.CPUAccessFlags = 0;
    check(device_->CreateTexture2D(&packed, nullptr, &xfb_), "CreateTexture2D (XFB)");
    check(device_->CreateUnorderedAccessView(xfb_.Get(), nullptr, &xfb_view_), "CreateUnorderedAccessView (XFB)");
    const auto cs = compile("cs_xfb", "cs_5_0");
    check(device_->CreateComputeShader(cs->GetBufferPointer(), cs->GetBufferSize(), nullptr, &cs_xfb_),
          "CreateComputeShader (XFB)");
    const auto cs_texture = compile("cs_texture", "cs_5_0");
    check(device_->CreateComputeShader(cs_texture->GetBufferPointer(), cs_texture->GetBufferSize(), nullptr, &cs_texture_),
          "CreateComputeShader (texture copy)");
    const auto cs_decode = compile("cs_decode", "cs_5_0");
    check(device_->CreateComputeShader(cs_decode->GetBufferPointer(), cs_decode->GetBufferSize(), nullptr, &cs_decode_),
          "CreateComputeShader (copy decode)");

    desc.Format = DXGI_FORMAT_R24G8_TYPELESS;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = 0;
    check(device_->CreateTexture2D(&desc, nullptr, &depth_), "CreateTexture2D (EFB depth)");
    view.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    check(device_->CreateShaderResourceView(depth_.Get(), &view, &depth_view_), "CreateShaderResourceView (EFB depth)");
    D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    check(device_->CreateDepthStencilView(depth_.Get(), &dsv, &dsv_), "CreateDepthStencilView (EFB)");
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    check(device_->CreateTexture2D(&desc, nullptr, &depth_staging_), "CreateTexture2D (EFB depth staging)");
    if (scale_ > 1) {
        // The same with more pixels, drawn into instead.
        small_rtv_ = rtv_;
        small_dsv_ = dsv_;
        D3D11_TEXTURE2D_DESC big{};
        big.Width = static_cast<UINT>(kEfbWidth * scale_);
        big.Height = static_cast<UINT>(kEfbHeight * scale_);
        big.MipLevels = big.ArraySize = 1;
        big.SampleDesc.Count = 1;
        big.Usage = D3D11_USAGE_DEFAULT;
        big.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        big.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        check(device_->CreateTexture2D(&big, nullptr, &big_color_), "CreateTexture2D (larger EFB colour)");
        rtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        check(device_->CreateRenderTargetView(big_color_.Get(), &rtv, rtv_.ReleaseAndGetAddressOf()), "CreateRenderTargetView (larger EFB)");
        rtv.Format = DXGI_FORMAT_R8G8B8A8_UINT;
        check(device_->CreateRenderTargetView(big_color_.Get(), &rtv, rtv_uint_.ReleaseAndGetAddressOf()),
              "CreateRenderTargetView (larger EFB, UINT)");
        view.Format = DXGI_FORMAT_R8G8B8A8_UINT;
        check(device_->CreateShaderResourceView(big_color_.Get(), &view, &big_color_view_), "CreateShaderResourceView (larger EFB)");
        view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        check(device_->CreateShaderResourceView(big_color_.Get(), &view, &big_color_unorm_),
              "CreateShaderResourceView (larger EFB, UNORM)");
        big.Format = DXGI_FORMAT_R24G8_TYPELESS;
        big.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        check(device_->CreateTexture2D(&big, nullptr, &big_depth_), "CreateTexture2D (larger EFB depth)");
        view.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        check(device_->CreateShaderResourceView(big_depth_.Get(), &view, &big_depth_view_), "CreateShaderResourceView (larger depth)");
        check(device_->CreateDepthStencilView(big_depth_.Get(), &dsv, dsv_.ReleaseAndGetAddressOf()), "CreateDepthStencilView (larger EFB)");
        const auto ps_down = compile("ps_down", "ps_5_0");
        check(device_->CreatePixelShader(ps_down->GetBufferPointer(), ps_down->GetBufferSize(), nullptr, &ps_down_),
              "CreatePixelShader (EFB in its own size)");
        drawn_ = true;
    }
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
    static_assert(offsetof(ClipVertex, tex) == 48 && sizeof(ClipVertex) == 48 + 8 * 12);
    std::array<D3D11_INPUT_ELEMENT_DESC, 11> elements{};
    elements[0] = {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(ClipVertex, pos), D3D11_INPUT_PER_VERTEX_DATA, 0};
    for (UINT c = 0; c < 2; ++c) {
        elements[1 + c] = {"COLOR", c, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,
                           static_cast<UINT>(offsetof(ClipVertex, color) + c * sizeof(ClipVertex::color[0])),
                           D3D11_INPUT_PER_VERTEX_DATA, 0};
    }
    for (UINT coords = 0; coords < layouts_.size(); ++coords) {
        for (UINT t = 0; t < 8; ++t) {
            const bool present = t < coords;
            elements[3 + t] = {"TEXCOORD", t, DXGI_FORMAT_R32G32B32_FLOAT, present ? 0u : 1u,
                               present ? static_cast<UINT>(offsetof(ClipVertex, tex) + t * sizeof(ClipVertex::tex[0])) : 0u,
                               D3D11_INPUT_PER_VERTEX_DATA, 0};
        }
        check(device_->CreateInputLayout(elements.data(), static_cast<UINT>(elements.size()), vs_draw->GetBufferPointer(),
                                         vs_draw->GetBufferSize(), &layouts_[coords]),
              "CreateInputLayout");
    }
    const std::array<float, 4> zeros{};
    const D3D11_BUFFER_DESC zero_desc{sizeof(zeros), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
    const D3D11_SUBRESOURCE_DATA zero_data{zeros.data(), 0, 0};
    check(device_->CreateBuffer(&zero_desc, &zero_data, &no_coords_), "CreateBuffer (absent coordinates)");

    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(ClearConstants);
    cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    check(device_->CreateBuffer(&cb, nullptr, &clear_constants_), "CreateBuffer (clear constants)");
    cb.ByteWidth = sizeof(CopyParams);
    check(device_->CreateBuffer(&cb, nullptr, &copy_params_), "CreateBuffer (XFB params)");
    cb.ByteWidth = sizeof(TextureCopyParams);
    check(device_->CreateBuffer(&cb, nullptr, &texture_copy_params_), "CreateBuffer (texture copy params)");
    cb.ByteWidth = sizeof(DecodeParams);
    check(device_->CreateBuffer(&cb, nullptr, &decode_params_), "CreateBuffer (copy decode params)");
    cb.ByteWidth = sizeof(PixelConstants);
    check(device_->CreateBuffer(&cb, nullptr, &pixel_constants_), "CreateBuffer (pixel constants)");
    cb.ByteWidth = sizeof(d3d11::GeneralConstants);
    check(device_->CreateBuffer(&cb, nullptr, &general_constants_), "CreateBuffer (general shader)");

    D3D11_RASTERIZER_DESC raster{};
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_NONE;  // gx::assemble culls on the CPU
    raster.DepthClipEnable = TRUE;
    raster.ScissorEnable = TRUE;
    check(device_->CreateRasterizerState(&raster, &rasterizer_), "CreateRasterizerState");

    context_->OMSetRenderTargets(1, rtv_.GetAddressOf(), dsv_.Get());
    context_->RSSetState(rasterizer_.Get());

    if (!shader_cache.empty()) {
        shader_cache_.emplace(shader_cache);
        for (const auto& [id, code] : shader_cache_->entries()) {
            // One the device refuses is left out, and compiled if it is needed.
            ComPtr<ID3D11PixelShader> shader;
            if (SUCCEEDED(device_->CreatePixelShader(code.data(), code.size(), nullptr, &shader)))
                cached_shaders_.emplace(id, std::move(shader));
        }
    }
    if (shaders_ == PixelShaders::Background) {
        compiler_.emplace(device_, 2);
        prepare_general_shaders();
    }
}

// Logic ops are rare, and only their own shaders draw them.
void D3d11Backend::prepare_general_shaders() {
    for (const bool early_z : {false, true}) {
        auto& slot = general_shaders_[early_z ? 2 : 0];
        auto hlsl = d3d11::generate_general_shader({false, early_z});
        slot.id = d3d11::ShaderCache::key_of(hlsl);
        slot.shader = cached_shader(slot.id);
        if (!slot.shader) slot.job = compiler_->compile(std::move(hlsl));
    }
    // The first run ever waits for them here, before the game starts. The driver translates a
    // shader when it is first drawn with, some 200 ms for these: that is done here too, with a
    // triangle that covers nothing.
    const D3D11_VIEWPORT vp{0, 0, 1, 1, 0, 1};
    context_->RSSetViewports(1, &vp);
    set_scissor({0, 0, 0, 0});
    context_->OMSetDepthStencilState(depth_state(false, D3D11_COMPARISON_ALWAYS, false), 0);
    context_->OMSetBlendState(write_mask_state(false, false), nullptr, 0xFFFFFFFF);
    context_->PSSetConstantBuffers(0, 1, pixel_constants_.GetAddressOf());
    context_->PSSetConstantBuffers(1, 1, general_constants_.GetAddressOf());
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vs_clear_.Get(), nullptr, 0);
    context_->VSSetConstantBuffers(0, 1, clear_constants_.GetAddressOf());
    for (const std::size_t v : {0, 2}) {
        auto& slot = general_shaders_[v];
        if (slot.job) slot.job->done.wait(false, std::memory_order_acquire);
        try {
            take(slot);
        } catch (const BackendError&) {
            continue;  // without it, a draw with a new key waits for its own
        }
        context_->PSSetShader(slot.shader.Get(), nullptr, 0);
        context_->Draw(3, 0);
    }
    context_->Flush();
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

ID3D11PixelShader* D3d11Backend::cached_shader(const d3d11::ShaderCache::Key& id) const {
    const auto it = cached_shaders_.find(id);
    return it == cached_shaders_.end() ? nullptr : it->second.Get();
}

ComPtr<ID3D11PixelShader> D3d11Backend::compile_now(const std::string& hlsl, const d3d11::ShaderCache::Key& id) {
    ScopedTimer compiling(profile, &Profile::shader_compile);
    const auto code = d3d11::compile_pixel_shader(hlsl);
    ComPtr<ID3D11PixelShader> shader;
    check(device_->CreatePixelShader(code.data(), code.size(), nullptr, &shader), "CreatePixelShader (GX TEV)");
    if (shader_cache_) shader_cache_->add(id, code);
    return shader;
}

bool D3d11Backend::take(KeyShader& slot) {
    if (slot.shader) return true;
    if (!slot.job || !slot.job->done.load(std::memory_order_acquire)) return false;
    const auto job = std::exchange(slot.job, nullptr);
    if (job->failure) std::rethrow_exception(job->failure);
    slot.shader = job->shader;
    if (shader_cache_) shader_cache_->add(slot.id, job->code);
    return true;
}

// The shader that draws any key, with its description of this one, or null if it was not prepared.
ID3D11PixelShader* D3d11Backend::general_shader(const PixelShaderKey& key, const PixelConstants& values) {
    const auto variant = d3d11::general_variant(key);
    auto& slot = general_shaders_[(variant.logic_op ? 1u : 0u) + (variant.early_z ? 2u : 0u)];
    if (!take(slot)) {
        if (shaders_ != PixelShaders::General) return nullptr;
        const auto hlsl = d3d11::generate_general_shader(variant);
        slot.shader = compile_now(hlsl, d3d11::ShaderCache::key_of(hlsl));
    }
    const auto constants = d3d11::general_constants(key, values);
    context_->UpdateSubresource(general_constants_.Get(), 0, nullptr, &constants, 0, 0);
    context_->PSSetConstantBuffers(1, 1, general_constants_.GetAddressOf());
    return slot.shader.Get();
}

ID3D11PixelShader* D3d11Backend::pixel_shader(const PixelShaderKey& key, const PixelConstants& constants) {
    if (shaders_ == PixelShaders::General) return general_shader(key, constants);
    auto& slot = pixel_shaders_[key];
    if (slot.shader) return slot.shader.Get();
    try {
        if (slot.job) {
            if (take(slot)) return slot.shader.Get();
            return general_shader(key, constants);
        }
        ScopedTimer timer(profile, &Profile::shader);
        auto hlsl = d3d11::generate_pixel_shader(key);
        slot.id = d3d11::ShaderCache::key_of(hlsl);
        slot.shader = cached_shader(slot.id);
        if (slot.shader) return slot.shader.Get();
        if (shaders_ == PixelShaders::Background) {
            if (auto* const general = general_shader(key, constants)) {
                slot.job = compiler_->compile(std::move(hlsl));
                return general;
            }
        }
        slot.shader = compile_now(hlsl, slot.id);
    } catch (...) {
        pixel_shaders_.erase(key);
        throw;
    }
    return slot.shader.Get();
}

void D3d11Backend::set_scissor(Rect rect) {
    const D3D11_RECT r{rect.x * scale_, rect.y * scale_, (rect.x + rect.width) * scale_, (rect.y + rect.height) * scale_};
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
        // Preserve point-sampled art, fixed LOD and single-level screen copies.
        // For oblique surfaces the GPU can sample along the longer texture axis.
        if (anisotropic_ && sampler.min_linear && sampler.mag_linear && sampler.max_lod > sampler.min_lod) {
            desc.Filter = D3D11_FILTER_ANISOTROPIC;
            desc.MaxAnisotropy = 8;
        }
        desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
        check(device_->CreateSamplerState(&desc, &slot), "CreateSamplerState");
    }
    return slot.Get();
}

void D3d11Backend::draw(const DrawState& state, std::span<const ClipVertex> triangles) {
    for (auto i = sequence_.size(); i < triangles.size(); ++i) sequence_.push_back(static_cast<std::uint32_t>(i));
    draw_indexed(state, triangles, std::span(sequence_).first(triangles.size()));
}

// Makes room for `bytes` and has them written there. Gives where. The caller has submitted what
// uses the stream if they do not fit after it.
template <typename Fill>
UINT D3d11Backend::append(Stream& stream, UINT bytes, UINT bind, Fill fill) {
    if (bytes > stream.capacity) {
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = std::max<UINT>(bytes, 4 * 1024 * 1024);
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = bind;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        stream.buffer.Reset();
        check(device_->CreateBuffer(&desc, nullptr, &stream.buffer), "CreateBuffer (geometry)");
        stream.capacity = desc.ByteWidth;
        stream.cursor = 0;
    }
    // DISCARD on wrap keeps queued draws on their old storage.
    if (!stream.fits(bytes)) stream.cursor = 0;
    const UINT at = stream.cursor;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    {
        ScopedTimer timer(profile, &Profile::vertex_map);
        check(context_->Map(stream.buffer.Get(), 0, at == 0 ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0, &mapped),
              "Map (geometry)");
    }
    fill(static_cast<std::uint8_t*>(mapped.pData) + at);
    context_->Unmap(stream.buffer.Get(), 0);
    stream.cursor += bytes;
    return at;
}

void D3d11Backend::draw_indexed(const DrawState& state, std::span<const ClipVertex> vertices,
                                std::span<const std::uint32_t> indices) {
    draw_vertices(state, vertices.size() * packed_stride(state.pixel.texgens), indices,
                  [&](std::uint8_t* to) { pack_vertices(vertices, state.pixel.texgens, to); });
}

void D3d11Backend::draw_packed(const DrawState& state, std::span<const std::uint8_t> vertices,
                               std::span<const std::uint32_t> indices) {
    draw_vertices(state, vertices.size(), indices,
                  [&](std::uint8_t* to) { std::memcpy(to, vertices.data(), vertices.size()); });
}

// `fill` writes that many bytes of packed vertices.
template <typename Fill>
void D3d11Backend::draw_vertices(const DrawState& state, std::size_t bytes, std::span<const std::uint32_t> indices, Fill fill) {
    if (indices.size() % 3 != 0) {
        throw BackendError("draw: " + std::to_string(indices.size()) + " vertices are not whole triangles");
    }
    // Nothing can be drawn into an empty viewport or scissor (Direct3D needs a viewport of
    // positive size; draw_state gives an empty scissor when the GX one covers no pixel).
    if (indices.empty() || state.viewport.width <= 0 || state.viewport.height <= 0 || state.scissor.width <= 0 ||
        state.scissor.height <= 0) {
        return;
    }
    if (state.pixel.logic_op != state.blend.logic_op) {
        throw BackendError("draw: the pixel shader's logic-op output and the blend state's logic op disagree");
    }

    const auto coords = std::min<std::size_t>(state.pixel.texgens, 8);
    const auto stride = static_cast<UINT>(packed_stride(state.pixel.texgens));
    const auto vertex_bytes = static_cast<UINT>(bytes), index_bytes = static_cast<UINT>(indices.size_bytes());
    if (!small_fetches_.empty() || pixels_coming_ != 0) poll_small_copies();
    // Only append whole triangle lists. Submit before DISCARD or any pipeline change. An equal
    // state has the same stride.
    const bool more = pending_indices_ && vertices_.fits(vertex_bytes) && indices_.fits(index_bytes) && state == pending_state_;
    if (!more) submit();
    const auto at = append(vertices_, vertex_bytes, D3D11_BIND_VERTEX_BUFFER, fill);
    const auto base = more ? (at - pending_first_vertex_) / stride : 0;
    const auto first = append(indices_, index_bytes, D3D11_BIND_INDEX_BUFFER, [&](std::uint8_t* to) {
        auto* out = reinterpret_cast<std::uint32_t*>(to);
        for (std::size_t i = 0; i < indices.size(); ++i) out[i] = indices[i] + base;
    });
    if (more) {
        pending_indices_ += static_cast<UINT>(indices.size());
        return;
    }
    // The textures the shader reads, by texture map: those the stages sample and those the
    // indirect stages in use read.
    std::array<ID3D11ShaderResourceView*, 8> views{};
    std::array<ID3D11SamplerState*, 8> samplers{};
    const auto bind = [&](unsigned map, const char* stage, unsigned index) {
        map &= 7u;
        if (views[map]) return;
        const auto id = state.textures[map].id;
        if (id == 0 || id > textures_.size() || !textures_[id - 1]) {
            throw BackendError(std::string("draw: ") + stage + std::to_string(index) + " samples texture map " +
                               std::to_string(map) + ", which has no texture");
        }
        views[map] = textures_[id - 1].Get();
        samplers[map] = sampler_state(state.samplers[map]);
    };
    for (unsigned n = 0; n < state.pixel.stages && n < state.pixel.stage.size(); ++n) {
        const TevStageKey& stage = state.pixel.stage[n];
        if (stage.texture && state.pixel.texgens != 0) bind(stage.texmap, "TEV stage ", n);
    }
    for (unsigned i = 0; i < state.pixel.ind_stages && i < state.pixel.indirect.size(); ++i) {
        if (state.pixel.indirect[i].used) bind(state.pixel.indirect[i].texmap, "indirect stage ", i);
    }
    ID3D11PixelShader* const ps = pixel_shader(state.pixel, state.constants);
    ID3D11BlendState* const blend = blend_state(state.blend);

    if (!constants_uploaded_ || std::memcmp(&last_constants_, &state.constants, sizeof(PixelConstants)) != 0) {
        PixelConstants constants = state.constants;
        constants.fog_float[3] = 1.0f / static_cast<float>(scale_);
        context_->UpdateSubresource(pixel_constants_.Get(), 0, nullptr, &constants, 0, 0);
        last_constants_ = state.constants;
        constants_uploaded_ = true;
    }

    const auto scale = static_cast<float>(scale_);
    const D3D11_VIEWPORT vp{state.viewport.x * scale,      state.viewport.y * scale, state.viewport.width * scale,
                            state.viewport.height * scale, state.viewport.min_depth, state.viewport.max_depth};
    context_->RSSetViewports(1, &vp);
    set_scissor(state.scissor);
    context_->OMSetRenderTargets(1, state.blend.logic_op ? rtv_uint_.GetAddressOf() : rtv_.GetAddressOf(), dsv_.Get());
    context_->OMSetDepthStencilState(depth_state(state.depth.enable, comparison(state.depth.func), state.depth.update), 0);
    context_->OMSetBlendState(blend, nullptr, 0xFFFFFFFF);
    context_->PSSetShaderResources(0, 8, views.data());
    context_->PSSetSamplers(0, 8, samplers.data());
    context_->PSSetConstantBuffers(0, 1, pixel_constants_.GetAddressOf());
    ID3D11Buffer* const buffers[]{vertices_.buffer.Get(), no_coords_.Get()};
    const UINT strides[]{stride, 0}, offsets[]{at, 0};
    context_->IASetInputLayout(layouts_[coords].Get());
    context_->IASetVertexBuffers(0, 2, buffers, strides, offsets);
    context_->IASetIndexBuffer(indices_.buffer.Get(), DXGI_FORMAT_R32_UINT, 0);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vs_draw_.Get(), nullptr, 0);
    context_->PSSetShader(ps, nullptr, 0);
    pending_state_ = state;
    pending_indices_ = static_cast<UINT>(indices.size());
    pending_first_index_ = first / sizeof(std::uint32_t);
    pending_first_vertex_ = at;
}

void D3d11Backend::clear(Rect rect, std::uint32_t rgba, std::uint32_t z, bool color, bool alpha, bool depth) {
    post([=, this] { clear_now(rect, rgba, z, color, alpha, depth); });
}

void D3d11Backend::clear_now(Rect rect, std::uint32_t rgba, std::uint32_t z, bool color, bool alpha, bool depth) {
    submit();
    if (!color && !alpha && !depth) return;
    ClearConstants constants{};
    for (int i = 0; i < 4; ++i) constants.color[i] = static_cast<float>((rgba >> (8 * i)) & 0xFF) / 255.0f;
    // z / (2^24 - 1) as a float, written through SV_Depth to D24_UNORM. WARP gives every 24-bit
    // value back exactly (tested); hardware may convert float to UNORM24 with a 1 LSB
    // difference near 1.0, where a float has fewer than 24 fractional bits.
    constants.depth = static_cast<float>(static_cast<double>(z & 0xFFFFFF) / 16777215.0);
    context_->UpdateSubresource(clear_constants_.Get(), 0, nullptr, &constants, 0, 0);

    const D3D11_VIEWPORT vp{0, 0, static_cast<float>(kEfbWidth * scale_), static_cast<float>(kEfbHeight * scale_), 0, 1};
    context_->RSSetViewports(1, &vp);
    set_scissor(rect);
    drawn_ = true;
    context_->OMSetRenderTargets(1, rtv_.GetAddressOf(), dsv_.Get());
    context_->OMSetDepthStencilState(depth_state(depth, D3D11_COMPARISON_ALWAYS, depth), 0);
    context_->OMSetBlendState(write_mask_state(color, alpha), nullptr, 0xFFFFFFFF);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vs_clear_.Get(), nullptr, 0);
    context_->PSSetShader(ps_clear_.Get(), nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, clear_constants_.GetAddressOf());
    invalidate_snapshots();
    context_->Draw(3, 0);
}

// Whoever reads the EFB as the console does calls this first, with nothing pending.
void D3d11Backend::bring_down() {
    if (scale_ == 1 || !drawn_) return;
    drawn_ = false;
    ClearConstants constants{};
    constants.color[0] = static_cast<float>(scale_);
    context_->UpdateSubresource(clear_constants_.Get(), 0, nullptr, &constants, 0, 0);
    const D3D11_VIEWPORT vp{0, 0, static_cast<float>(kEfbWidth), static_cast<float>(kEfbHeight), 0, 1};
    const D3D11_RECT all{0, 0, kEfbWidth, kEfbHeight};
    context_->RSSetViewports(1, &vp);
    context_->RSSetScissorRects(1, &all);
    context_->OMSetRenderTargets(1, small_rtv_.GetAddressOf(), small_dsv_.Get());
    context_->OMSetDepthStencilState(depth_state(true, D3D11_COMPARISON_ALWAYS, true), 0);
    context_->OMSetBlendState(write_mask_state(true, true), nullptr, 0xFFFFFFFF);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vs_clear_.Get(), nullptr, 0);
    context_->PSSetShader(ps_down_.Get(), nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, clear_constants_.GetAddressOf());
    ID3D11ShaderResourceView* sources[]{big_color_unorm_.Get(), big_depth_view_.Get()};
    context_->PSSetShaderResources(2, 2, sources);
    context_->Draw(3, 0);
    sources[0] = sources[1] = nullptr;
    context_->PSSetShaderResources(2, 2, sources);
    context_->OMSetRenderTargets(0, nullptr, nullptr);
}

void D3d11Backend::stage_pixels(bool depth, Rect area) {
    if (depth) {
        // D3D11 requires whole depth-stencil copies.
        context_->CopyResource(depth_staging_.Get(), depth_.Get());
    } else {
        const D3D11_BOX box{static_cast<UINT>(area.x), static_cast<UINT>(area.y), 0,
                            static_cast<UINT>(area.x + area.width), static_cast<UINT>(area.y + area.height), 1};
        context_->CopySubresourceRegion(color_staging_.Get(), 0, box.left, box.top, 0, color_.Get(), 0, &box);
    }
    snapshots_[depth].staged = area;
}

std::span<const std::uint32_t> D3d11Backend::read_back(Rect rect, std::span<std::uint32_t> out, bool depth,
                                                       bool allow_view) {
    std::span<const std::uint32_t> pixels;
    draw_thread([&] { pixels = read_back_now(rect, out, depth, allow_view); });
    return pixels;
}

std::span<const std::uint32_t> D3d11Backend::read_back_now(Rect rect, std::span<std::uint32_t> out, bool depth,
                                                           bool allow_view) {
    submit();
    bring_down();
    if (rect.x < 0 || rect.y < 0 || rect.width <= 0 || rect.height <= 0 || rect.width > kEfbWidth - rect.x ||
        rect.height > kEfbHeight - rect.y) {
        throw BackendError("EFB read of " + std::to_string(rect.width) + "x" + std::to_string(rect.height) + " at (" +
                           std::to_string(rect.x) + ", " + std::to_string(rect.y) + ") is outside the EFB");
    }
    if (out.size() != static_cast<std::size_t>(rect.width) * static_cast<std::size_t>(rect.height)) {
        throw BackendError("EFB read of " + std::to_string(rect.width) + "x" + std::to_string(rect.height) + " into " +
                           std::to_string(out.size()) + " values");
    }
    const auto contains = [rect](Rect a) {
        return rect.x >= a.x && rect.y >= a.y && rect.x + rect.width <= a.x + a.width &&
               rect.y + rect.height <= a.y + a.height;
    };
    // Remember actual requests between raster writes. Stage their bounding
    // boxes together next time, but never reuse pixels across raster writes.
    if (!current_read_) {
        for (auto& pattern : recent_reads_) {
            if (pattern.first == rect && pattern.depth == depth) {
                current_read_ = &pattern;
                // Submit the other plane first so the first map waits for both.
                if (pattern.areas[!depth].width) stage_pixels(!depth, pattern.areas[!depth]);
                stage_pixels(depth, pattern.areas[depth]);
                break;
            }
        }
        if (!current_read_) current_read_ = &recent_reads_[next_read_++ % recent_reads_.size()];
        *current_read_ = {rect, depth, {}};
    }
    auto& requested = current_read_->areas[depth];
    if (!requested.width) requested = rect;
    if (!contains(requested)) {
        const int left = std::min(rect.x, requested.x), top = std::min(rect.y, requested.y);
        requested = {left, top, std::max(rect.x + rect.width, requested.x + requested.width) - left,
                     std::max(rect.y + rect.height, requested.y + requested.height) - top};
    }
    auto& image = snapshots_[depth];
    if (!contains(image.available)) {
        if (!contains(image.staged)) stage_pixels(depth, requested);
        auto* staging = depth ? depth_staging_.Get() : color_staging_.Get();
        const auto area = image.staged;
        image.pixels.resize(static_cast<std::size_t>(area.width) * area.height);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        {
            ScopedTimer timer(profile, &Profile::efb_map);
            check(context_->Map(staging, 0, D3D11_MAP_READ, 0, &mapped), "Map (EFB staging)");
        }
        const auto* src = static_cast<const std::uint8_t*>(mapped.pData);
        for (int y = 0; y < area.height; ++y) {
            const auto* row = reinterpret_cast<const std::uint32_t*>(src + (area.y + y) * mapped.RowPitch) + area.x;
            auto* dst = image.pixels.data() + y * area.width;
            if (depth) {
                std::transform(row, row + area.width, dst, [](std::uint32_t pixel) { return pixel & 0x00FFFFFFu; });
            } else {
                std::copy_n(row, area.width, dst);
            }
        }
        context_->Unmap(staging, 0);
        image.available = area;
    }
    const auto area = image.available;
    if (allow_view && rect.width == area.width) {
        // Containment already guarantees the same x and contiguous rows.
        const auto start = static_cast<std::size_t>(rect.y - area.y) * area.width;
        return std::span(image.pixels).subspan(start, out.size());
    }
    for (int y = 0; y < rect.height; ++y) {
        const auto offset = (rect.y - area.y + y) * area.width + rect.x - area.x;
        std::copy_n(image.pixels.data() + offset, rect.width, out.data() + y * rect.width);
    }
    return out;
}

bool D3d11Backend::read_xfb(Rect rect, std::span<std::uint8_t> dst, std::uint32_t stride,
                            float scale, float gamma, std::uint32_t filter_sum) {
    bool done = false;
    draw_thread([&] { done = read_xfb_now(rect, dst, stride, scale, gamma, filter_sum); });
    return done;
}

bool D3d11Backend::read_xfb_now(Rect rect, std::span<std::uint8_t> dst, std::uint32_t stride,
                                float scale, float gamma, std::uint32_t filter_sum) {
    submit();
    bring_down();
    if (rect.x < 0 || rect.y < 0 || rect.width <= 0 || rect.height <= 0 || (rect.width & 1) ||
        rect.width > kEfbWidth - rect.x || rect.height > kEfbHeight - rect.y || !(scale > 0 && scale <= 256))
        return false;
    const auto rows = xfb_copy_rows(rect.height, scale);
    const auto row_bytes = static_cast<UINT>(rect.width) * 2;
    if (std::uint64_t{rows - 1} * stride + row_bytes > dst.size()) return false;
    const CopyParams params{static_cast<UINT>(rect.x), static_cast<UINT>(rect.y),
                            static_cast<UINT>(rect.width / 2), static_cast<UINT>(rect.height),
                            xfb_levels(gamma, filter_sum)};
    context_->UpdateSubresource(copy_params_.Get(), 0, nullptr, &params, 0, 0);
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    context_->CSSetShader(cs_xfb_.Get(), nullptr, 0);
    context_->CSSetConstantBuffers(1, 1, copy_params_.GetAddressOf());
    context_->CSSetShaderResources(0, 1, color_view_.GetAddressOf());
    context_->CSSetUnorderedAccessViews(0, 1, xfb_view_.GetAddressOf(), nullptr);
    context_->Dispatch((params.pairs + 15) / 16, (params.height + 7) / 8, 1);
    ID3D11ShaderResourceView* no_source = nullptr;
    ID3D11UnorderedAccessView* no_target = nullptr;
    context_->CSSetShaderResources(0, 1, &no_source);
    context_->CSSetUnorderedAccessViews(0, 1, &no_target, nullptr);
    const D3D11_BOX box{0, 0, 0, params.pairs, params.height, 1};
    context_->CopySubresourceRegion(xfb_staging_.Get(), 0, 0, 0, 0, xfb_.Get(), 0, &box);
    // Submit before computing the VI row mapping. MEM1 must be current on return.
    context_->Flush();
    xfb_rows_.resize(rows);
    for (UINT i = 0; i < rows; ++i) xfb_rows_[i] = static_cast<UINT>(xfb_source_row(i, scale, rect.height));
    D3D11_MAPPED_SUBRESOURCE mapped{};
    {
        ScopedTimer timer(profile, &Profile::xfb_map);
        check(context_->Map(xfb_staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Map (packed XFB)");
    }
    const auto* src = static_cast<const std::uint8_t*>(mapped.pData);
    for (UINT i = 0; i < rows; ++i)
        std::memcpy(dst.data() + std::size_t{i} * stride, src + xfb_rows_[i] * mapped.RowPitch, row_bytes);
    context_->Unmap(xfb_staging_.Get(), 0);
    return true;
}

std::uint32_t D3d11Backend::copy_slot(UINT width, UINT height) {
    auto it = std::ranges::find_if(copies_, [&](const CopySlot& s) {
        return !s.used && s.width == width && s.height == height;
    });
    if (it == copies_.end()) {
        auto& slot = copies_.emplace_back();
        slot.width = width;
        slot.height = height;
        if (std::size_t{width} * height <= kFetchedCopy) slot.few.resize(std::size_t{width} * height);
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R32_UINT;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        check(device_->CreateTexture2D(&desc, nullptr, &slot.image), "CreateTexture2D (deferred copy)");
        check(device_->CreateShaderResourceView(slot.image.Get(), nullptr, &slot.image_view),
              "CreateShaderResourceView (deferred copy)");
        check(device_->CreateUnorderedAccessView(slot.image.Get(), nullptr, &slot.image_target),
              "CreateUnorderedAccessView (deferred copy)");
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        check(device_->CreateTexture2D(&desc, nullptr, &slot.staging), "CreateTexture2D (deferred copy staging)");
        it = std::prev(copies_.end());
    }
    return static_cast<std::uint32_t>(it - copies_.begin() + 1);
}

D3d11Backend::CopySlot& D3d11Backend::used_slot(std::uint32_t ticket) {
    if (ticket == 0 || ticket > copies_.size() || !copies_[ticket - 1].used)
        throw BackendError("deferred copy " + std::to_string(ticket) + " does not exist");
    return copies_[ticket - 1];
}

void D3d11Backend::dispatch(ID3D11ComputeShader* shader, UINT groups_x, UINT groups_y,
                            std::array<ID3D11ShaderResourceView*, 2> sources, ID3D11UnorderedAccessView* target) {
    context_->CSSetShader(shader, nullptr, 0);
    context_->CSSetShaderResources(0, 2, sources.data());
    context_->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
    context_->Dispatch(groups_x, groups_y, 1);
    sources = {};
    target = nullptr;
    context_->CSSetShaderResources(0, 2, sources.data());
    context_->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
}

std::uint32_t D3d11Backend::begin_xfb_copy(Rect rect, float gamma, std::uint32_t filter_sum) {
    if (rect.x < 0 || rect.y < 0 || rect.width <= 0 || rect.height <= 0 || (rect.width & 1) ||
        rect.width > kEfbWidth - rect.x || rect.height > kEfbHeight - rect.y)
        return 0;
    const CopyParams params{static_cast<UINT>(rect.x), static_cast<UINT>(rect.y), static_cast<UINT>(rect.width / 2),
                            static_cast<UINT>(rect.height), xfb_levels(gamma, filter_sum)};
    const auto ticket = copy_slot(params.pairs, params.height);
    auto& slot = copies_[ticket - 1];
    slot.used = true;
    slot.fetching = false;
    post([this, params, &slot = std::as_const(slot)] {
        submit();
        bring_down();
        context_->UpdateSubresource(copy_params_.Get(), 0, nullptr, &params, 0, 0);
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        context_->CSSetConstantBuffers(1, 1, copy_params_.GetAddressOf());
        dispatch(cs_xfb_.Get(), (params.pairs + 15) / 16, (params.height + 7) / 8, {color_view_.Get(), nullptr},
                 slot.image_target.Get());
        context_->CopyResource(slot.staging.Get(), slot.image.Get());
        // The frame is complete. Start it now so it is ready when the VI asks for it.
        context_->Flush();
    });
    slot.picture_queued = false;
    const int height = std::min(shown_height_, static_cast<int>(slot.height));
    if (share_ && share_picture(slot, height, scale_)) {
        if (scale_ == 1) queue_picture(slot);
        else queue_big_picture(slot, params);
    }
    return ticket;
}

std::uint32_t D3d11Backend::begin_texture_copy(const TextureCopy& copy, Rect src) {
    const auto size = texture_copy_size(copy, src);
    if (src.x < 0 || src.y < 0 || src.width <= 0 || src.height <= 0 || src.width > kEfbWidth - src.x ||
        src.height > kEfbHeight - src.y || size.padded_width <= 0 || size.padded_height <= 0 || copy.efb_format > 3)
        return 0;
    TextureCopyParams params{};
    params.x = src.x;
    params.y = src.y;
    params.width = static_cast<UINT>(size.padded_width);
    params.height = static_cast<UINT>(size.padded_height);
    params.top = copy.clamp_top ? src.y : 0;
    params.bottom = (copy.clamp_bottom ? src.y + src.height : kEfbHeight) - 1;
    params.efb_format = copy.efb_format;
    params.half = copy.half;
    std::ranges::copy(copy.filter, params.filter);
    params.intensity = copy.intensity;
    params.gamma = xfb_levels(copy.gamma, 64);  // filter sum 64: the gamma table alone
    const auto ticket = copy_slot(params.width, params.height);
    auto& slot = copies_[ticket - 1];
    slot.used = true;
    slot.fetching = false;
    const auto texels = std::size_t{slot.width} * slot.height;
    slot.serial = texels <= kFetchedCopy ? ++copy_serial_ : 0;
    slot.big = scale_ > 1 && texels > kSmallCopy;  // the game reads the small ones itself
    if (slot.big && !slot.big_view) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = slot.width * static_cast<UINT>(scale_);
        desc.Height = slot.height * static_cast<UINT>(scale_);
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R32_UINT;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> image;
        check(device_->CreateTexture2D(&desc, nullptr, &image), "CreateTexture2D (larger copy)");
        check(device_->CreateShaderResourceView(image.Get(), nullptr, &slot.big_view), "CreateShaderResourceView (larger copy)");
        check(device_->CreateUnorderedAccessView(image.Get(), nullptr, &slot.big_target), "CreateUnorderedAccessView (larger copy)");
    }
    if (slot.big) {
        auto big = params;
        big.x *= scale_;
        big.y *= scale_;
        big.width *= static_cast<UINT>(scale_);
        big.height *= static_cast<UINT>(scale_);
        big.top *= scale_;
        big.bottom = big.bottom * scale_ + scale_ - 1;
        big.right = kEfbWidth * scale_ - 1;
        big.line = scale_;
        post([this, big, target = slot.big_target] {
            submit();
            context_->UpdateSubresource(texture_copy_params_.Get(), 0, nullptr, &big, 0, 0);
            context_->OMSetRenderTargets(0, nullptr, nullptr);
            context_->CSSetConstantBuffers(2, 1, texture_copy_params_.GetAddressOf());
            dispatch(cs_texture_.Get(), (big.width + 7) / 8, (big.height + 7) / 8, {big_color_view_.Get(), big_depth_view_.Get()},
                     target.Get());
        });
    }
    post([this, params, &slot, serial = slot.serial] {
        submit();
        bring_down();
        context_->UpdateSubresource(texture_copy_params_.Get(), 0, nullptr, &params, 0, 0);
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        context_->CSSetConstantBuffers(2, 1, texture_copy_params_.GetAddressOf());
        dispatch(cs_texture_.Get(), (params.width + 7) / 8, (params.height + 7) / 8,
                 {color_view_.Get(), depth_view_.Get()}, slot.image_target.Get());
        context_->CopyResource(slot.staging.Get(), slot.image.Get());
        if (!serial) return;
        std::erase_if(small_fetches_, [&](const SmallFetch& f) { return f.slot == &slot; });
        small_fetches_.push_back({&slot, serial});
        flush_small_ = true;
    });
    return ticket;
}

bool D3d11Backend::fetch_pixel(int x, int y, bool depth, std::shared_ptr<std::atomic<std::uint64_t>> out) {
    if (x < 0 || y < 0 || x >= kEfbWidth || y >= kEfbHeight) return false;
    post([this, x = static_cast<UINT>(x), y = static_cast<UINT>(y), depth, out = std::move(out)] {
        submit();
        bring_down();
        auto it = std::ranges::find_if(pixel_fetches_, [&](const PixelFetch& f) { return !f.out && f.depth == depth; });
        if (it == pixel_fetches_.end()) {
            D3D11_TEXTURE2D_DESC desc;
            (depth ? depth_staging_ : color_staging_)->GetDesc(&desc);
            if (!depth) desc.Width = desc.Height = 1;
            PixelFetch made{.depth = depth};
            check(device_->CreateTexture2D(&desc, nullptr, &made.staging), "CreateTexture2D (pixel staging)");
            it = pixel_fetches_.insert(pixel_fetches_.end(), std::move(made));
        }
        it->x = x, it->y = y, it->out = out;
        ++pixels_coming_;
        if (depth) {
            context_->CopyResource(it->staging.Get(), depth_.Get());  // whole, as D3D11 requires
        } else {
            const D3D11_BOX box{x, y, 0, x + 1, y + 1, 1};
            context_->CopySubresourceRegion(it->staging.Get(), 0, 0, 0, 0, color_.Get(), 0, &box);
        }
        flush_small_ = true;
    });
    return true;
}

void D3d11Backend::poll_pixels() {
    for (auto& f : pixel_fetches_) {
        if (!f.out) continue;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (context_->Map(f.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK) continue;
        std::uint32_t value = 0;
        const auto at = f.depth ? std::size_t{f.y} * mapped.RowPitch + std::size_t{f.x} * 4 : 0;
        std::memcpy(&value, static_cast<const std::uint8_t*>(mapped.pData) + at, 4);
        context_->Unmap(f.staging.Get(), 0);
        f.out->store(kPixelReady | (f.depth ? value & 0x00FFFFFF : value), std::memory_order_release);
        f.out.reset();
        --pixels_coming_;
    }
}

// Never waits: what the GPU has not finished is left for the next draw, or for read_copy().
void D3d11Backend::poll_small_copies() {
    if (flush_small_) {
        flush_small_ = false;
        context_->Flush();
        return;
    }
    poll_pixels();
    while (!small_fetches_.empty()) {
        const auto [slot, serial] = small_fetches_.front();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (context_->Map(slot->staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK) return;
        const auto* src = static_cast<const std::uint8_t*>(mapped.pData);
        for (std::size_t y = 0; y < slot->height; ++y)
            std::memcpy(slot->few.data() + y * slot->width, src + y * mapped.RowPitch, std::size_t{slot->width} * 4);
        context_->Unmap(slot->staging.Get(), 0);
        slot->small_ready.store(serial, std::memory_order_release);
        small_fetches_.pop_front();
    }
}

void D3d11Backend::read_slot(ID3D11Texture2D* staging, UINT width, UINT height, std::span<std::uint32_t> out) {
    submit();
    D3D11_MAPPED_SUBRESOURCE mapped{};
    check(context_->Map(staging, 0, D3D11_MAP_READ, 0, &mapped), "Map (deferred copy)");
    const auto* src = static_cast<const std::uint8_t*>(mapped.pData);
    for (std::size_t y = 0; y < height; ++y)
        std::memcpy(out.data() + y * width, src + y * mapped.RowPitch, std::size_t{width} * 4);
    context_->Unmap(staging, 0);
}

void D3d11Backend::prefetch_copy(std::uint32_t ticket) {
    auto& slot = used_slot(ticket);
    if (slot.fetching) return;
    slot.pixels.resize(std::size_t{slot.width} * slot.height);
    slot.fetching = true;
    slot.fetched = post([this, staging = slot.staging.Get(), w = slot.width, h = slot.height, out = std::span(slot.pixels)] {
        read_slot(staging, w, h, out);
    });
}

void D3d11Backend::read_copy(std::uint32_t ticket, std::span<std::uint32_t> out) {
    const auto& slot = used_slot(ticket);
    if (out.size() != std::size_t{slot.width} * slot.height) throw BackendError("read_copy: wrong output size");
    ScopedTimer timer(profile, &Profile::copy_map);
    if (slot.fetching) {
        if (slot.fetched) wait(slot.fetched);
        std::ranges::copy(slot.pixels, out.begin());
        return;
    }
    if (slot.serial && slot.small_ready.load(std::memory_order_acquire) == slot.serial) {
        std::copy_n(slot.few.begin(), out.size(), out.begin());
        return;
    }
    draw_thread([&] { read_slot(slot.staging.Get(), slot.width, slot.height, out); });
}

TextureHandle D3d11Backend::copy_texture(std::uint32_t ticket, EfbCopyFormat copy, TextureFormat format, int w, int h) {
    auto& slot = used_slot(ticket);
    if (w <= 0 || h <= 0 || static_cast<UINT>(w) > slot.width || static_cast<UINT>(h) > slot.height) return {};
    const auto scale = slot.big ? static_cast<UINT>(scale_) : 1u;
    if (slot.texture_width != w || slot.texture_height != h || slot.texture_big != slot.big) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(w) * scale;
        desc.Height = static_cast<UINT>(h) * scale;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> texture;
        check(device_->CreateTexture2D(&desc, nullptr, &texture), "CreateTexture2D (copy texture)");
        D3D11_UNORDERED_ACCESS_VIEW_DESC target{};
        target.Format = DXGI_FORMAT_R32_UINT;
        target.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11UnorderedAccessView> uav;
        check(device_->CreateUnorderedAccessView(texture.Get(), &target, &uav), "CreateUnorderedAccessView (copy texture)");
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipLevels = 1;
        ComPtr<ID3D11ShaderResourceView> srv;
        check(device_->CreateShaderResourceView(texture.Get(), &view, &srv), "CreateShaderResourceView (copy texture)");
        if (slot.texture.id) post([this, id = slot.texture.id, view = std::move(srv)] { textures_[id - 1] = view; });
        else slot.texture = add_view(std::move(srv));
        slot.texture_target = std::move(uav);
        slot.texture_width = w;
        slot.texture_height = h;
        slot.texture_big = slot.big;
    }
    const DecodeParams params{static_cast<UINT>(w) * scale, static_cast<UINT>(h) * scale, static_cast<UINT>(copy),
                              static_cast<UINT>(format)};
    decode(params, slot.big ? slot.big_view : slot.image_view, slot.texture_target);
    return slot.texture;
}

void D3d11Backend::decode(const DecodeParams& params, const ComPtr<ID3D11ShaderResourceView>& source,
                          const ComPtr<ID3D11UnorderedAccessView>& target) {
    post([this, params, source, target] {
        submit();
        // A slot's last draw may have left its texture bound; a bound source cannot be a target.
        std::array<ID3D11ShaderResourceView*, 8> none{};
        context_->PSSetShaderResources(0, 8, none.data());
        context_->UpdateSubresource(decode_params_.Get(), 0, nullptr, &params, 0, 0);
        context_->CSSetConstantBuffers(3, 1, decode_params_.GetAddressOf());
        dispatch(cs_decode_.Get(), (params.width + 7) / 8, (params.height + 7) / 8, {source.Get(), nullptr}, target.Get());
    });
}

TextureHandle D3d11Backend::compose_texture(std::span<const CopyPart> parts, EfbCopyFormat copy, TextureFormat format, int w,
                                            int h, unsigned levels, TextureHandle base) {
    if (w <= 0 || h <= 0 || levels == 0) return {};
    // The levels of a mipmap keep the console's size: with other ones the GPU would pick others.
    const bool big = levels == 1 && !base.id && std::ranges::all_of(parts, [&](const CopyPart& p) { return used_slot(p.ticket).big; });
    const int scale = big ? scale_ : 1, width = w * scale, height = h * scale;
    auto it = std::ranges::find_if(composed_, [&](const ComposedTexture& c) {
        return !c.used && c.width == width && c.height == height && c.levels == levels;
    });
    if (it == composed_.end()) {
        ComposedTexture made{.width = width, .height = height, .levels = levels};
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(width);
        desc.Height = static_cast<UINT>(height);
        desc.MipLevels = levels;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> texture;
        check(device_->CreateTexture2D(&desc, nullptr, &texture), "CreateTexture2D (composed texture)");
        for (unsigned level = 0; level < levels; ++level) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC target{};
            target.Format = DXGI_FORMAT_R32_UINT;
            target.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            target.Texture2D.MipSlice = level;
            check(device_->CreateUnorderedAccessView(texture.Get(), &target, &made.targets.emplace_back()),
                  "CreateUnorderedAccessView (composed texture)");
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipLevels = levels;
        check(device_->CreateShaderResourceView(texture.Get(), &view, &made.view), "CreateShaderResourceView (composed texture)");
        it = composed_.insert(composed_.end(), std::move(made));
    }
    it->used = true;
    it->texture = add_view(it->view);
    if (base.id) {
        post([this, id = base.id, view = it->view] {
            submit();
            std::array<ID3D11ShaderResourceView*, 8> none{};
            context_->PSSetShaderResources(0, 8, none.data());
            ComPtr<ID3D11Resource> from, to;
            textures_[id - 1]->GetResource(&from);
            view->GetResource(&to);
            context_->CopyResource(to.Get(), from.Get());
        });
    }
    for (const auto& part : parts) {
        const auto& slot = used_slot(part.ticket);
        const int level_w = std::max(1, w >> part.level) * scale, level_h = std::max(1, h >> part.level) * scale;
        const int x = part.x * scale, y = part.y * scale;
        if (part.level >= levels || x >= level_w || y >= level_h) continue;  // all of it is padding
        const DecodeParams params{static_cast<UINT>(std::min(static_cast<int>(slot.width) * scale, level_w - x)),
                                  static_cast<UINT>(std::min(static_cast<int>(slot.height) * scale, level_h - y)),
                                  static_cast<UINT>(copy), static_cast<UINT>(format), static_cast<UINT>(x), static_cast<UINT>(y)};
        decode(params, big ? slot.big_view : slot.image_view, it->targets[part.level]);
    }
    return it->texture;
}

bool D3d11Backend::share_picture(CopySlot& slot, int height, int scale) {
    const int width = static_cast<int>(slot.width) * 2 * scale;
    height *= scale;
    slot.picture_scale = scale;
    if (height <= 0) return false;
    if (slot.picture.width == width && slot.picture.height == height) return slot.picture.handle != nullptr;
    // A device or format that cannot share gives no picture, which is not an error.
    if (!cs_show_) {
        const auto cs = compile("cs_show", "cs_5_0");
        check(device_->CreateComputeShader(cs->GetBufferPointer(), cs->GetBufferSize(), nullptr, &cs_show_),
              "CreateComputeShader (picture)");
        const auto cs_efb = compile("cs_show_efb", "cs_5_0");
        check(device_->CreateComputeShader(cs_efb->GetBufferPointer(), cs_efb->GetBufferSize(), nullptr, &cs_show_efb_),
              "CreateComputeShader (picture of the EFB)");
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = 16;
        cb.Usage = D3D11_USAGE_DEFAULT;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        check(device_->CreateBuffer(&cb, nullptr, &show_params_), "CreateBuffer (picture params)");
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11UnorderedAccessView> target;
    ComPtr<IDXGIKeyedMutex> lock;
    ComPtr<IDXGIResource> resource;
    HANDLE handle = nullptr;
    const bool shared = SUCCEEDED(device_->CreateTexture2D(&desc, nullptr, &texture)) &&
                        SUCCEEDED(device_->CreateUnorderedAccessView(texture.Get(), nullptr, &target)) &&
                        SUCCEEDED(texture.As(&lock)) && SUCCEEDED(texture.As(&resource)) &&
                        SUCCEEDED(resource->GetSharedHandle(&handle));
    slot.picture = {shared ? handle : nullptr, width, height, 0};
    slot.picture_target = std::move(target);
    slot.picture_lock = std::move(lock);
    slot.picture_queued = false;
    return slot.picture.handle != nullptr;
}

void D3d11Backend::queue_picture(CopySlot& slot) {
    const std::array<UINT, 4> params{slot.width, static_cast<UINT>(slot.picture.height), 0, 0};
    slot.picture_queued = true;
    slot.shown = post([this, params, source = slot.image_view, target = slot.picture_target, lock = slot.picture_lock] {
        submit();
        // The other device only holds it while it presents. S_OK, not a success code: a timeout is one.
        if (lock->AcquireSync(0, 1000) != S_OK) throw BackendError("the window does not release the picture");
        context_->UpdateSubresource(show_params_.Get(), 0, nullptr, params.data(), 0, 0);
        context_->CSSetConstantBuffers(4, 1, show_params_.GetAddressOf());
        dispatch(cs_show_.Get(), (params[0] + 7) / 8, (params[1] + 7) / 8, {source.Get(), nullptr}, target.Get());
        check(lock->ReleaseSync(0), "ReleaseSync (picture)");
        context_->Flush();
    });
}

// While the EFB still has it.
void D3d11Backend::queue_big_picture(CopySlot& slot, CopyParams params) {
    params.x *= static_cast<UINT>(scale_);
    params.y *= static_cast<UINT>(scale_);
    params.pairs = static_cast<UINT>(slot.picture.width);  // here, pixels
    params.height = static_cast<UINT>(slot.picture.height);
    slot.picture_queued = true;
    slot.shown = post([this, params, target = slot.picture_target, lock = slot.picture_lock] {
        submit();
        if (lock->AcquireSync(0, 1000) != S_OK) throw BackendError("the window does not release the picture");
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        context_->UpdateSubresource(copy_params_.Get(), 0, nullptr, &params, 0, 0);
        context_->CSSetConstantBuffers(1, 1, copy_params_.GetAddressOf());
        dispatch(cs_show_efb_.Get(), (params.pairs + 7) / 8, (params.height + 7) / 8, {big_color_view_.Get(), nullptr}, target.Get());
        check(lock->ReleaseSync(0), "ReleaseSync (picture)");
        context_->Flush();
    });
}

SharedPicture D3d11Backend::show_copy(std::uint32_t ticket, int height) {
    auto& slot = used_slot(ticket);
    if (height <= 0 || static_cast<UINT>(height) > slot.height) return {};
    share_ = true;
    shown_height_ = height;
    // Made as the copy was, perhaps in the larger size; what is left of the copy has only its own.
    const bool same = slot.picture_queued && slot.picture.height == height * slot.picture_scale;
    if (!same) {
        if (!share_picture(slot, height, 1)) return {};
        queue_picture(slot);
    }
    auto picture = slot.picture;
    picture.work = slot.shown;
    return picture;
}

void D3d11Backend::release_copy(std::uint32_t ticket) noexcept {
    if (ticket > 0 && ticket <= copies_.size()) copies_[ticket - 1].used = false;
}

void D3d11Backend::read_color(Rect rect, std::span<std::uint32_t> rgba) {
    read_back(rect, rgba, false);
}

void D3d11Backend::read_depth(Rect rect, std::span<std::uint32_t> z24) {
    read_back(rect, z24, true);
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
    return add_view(std::move(view));
}

TextureHandle D3d11Backend::add_view(ComPtr<ID3D11ShaderResourceView> view) {
    const auto index = static_cast<std::size_t>(std::ranges::find(texture_used_, false) - texture_used_.begin());
    if (index == texture_used_.size()) texture_used_.push_back(true);
    else texture_used_[index] = true;
    post([this, index, view = std::move(view)] {
        if (index >= textures_.size()) textures_.resize(index + 1);
        textures_[index] = view;
    });
    return TextureHandle{static_cast<std::uint32_t>(index + 1)};
}

// The device can create resources on any thread.
std::shared_ptr<void> D3d11Backend::make_pack_texture(const PackPicture& picture) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(picture.width);
    desc.Height = static_cast<UINT>(picture.height);
    desc.MipLevels = picture.levels;
    desc.ArraySize = 1;
    switch (picture.format) {
    case PackPicture::Format::Rgba8: desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; break;
    case PackPicture::Format::Bc1: desc.Format = DXGI_FORMAT_BC1_UNORM; break;
    case PackPicture::Format::Bc2: desc.Format = DXGI_FORMAT_BC2_UNORM; break;
    case PackPicture::Format::Bc3: desc.Format = DXGI_FORMAT_BC3_UNORM; break;
    case PackPicture::Format::Bc7: desc.Format = DXGI_FORMAT_BC7_UNORM; break;
    }
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::array<D3D11_SUBRESOURCE_DATA, D3D11_REQ_MIP_LEVELS> data{};
    if (picture.levels == 0 || picture.levels > data.size()) return {};
    std::size_t offset = 0;
    for (unsigned level = 0; level < picture.levels; ++level) {
        const auto layout = picture.layout(level);
        if (offset + layout.size() > picture.bytes.size()) return {};
        data[level] = {picture.bytes.data() + offset, static_cast<UINT>(layout.pitch), 0};
        offset += layout.size();
    }
    ComPtr<ID3D11Texture2D> texture;
    auto view = std::make_shared<ComPtr<ID3D11ShaderResourceView>>();
    if (FAILED(device_->CreateTexture2D(&desc, data.data(), &texture)) ||
        FAILED(device_->CreateShaderResourceView(texture.Get(), nullptr, view->GetAddressOf()))) return {};
    return view;
}

std::size_t D3d11Backend::pack_budget() const {
    constexpr std::size_t kLeast = 256u << 20, kMost = std::size_t{4} << 30;
    ComPtr<IDXGIDevice> device;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(device_.As(&device)) || FAILED(device->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&desc))) return kLeast;
    return std::clamp(static_cast<std::size_t>(desc.DedicatedVideoMemory) / 2, kLeast, kMost);
}

TextureHandle D3d11Backend::add_pack_texture(const std::shared_ptr<void>& made) {
    return add_view(*std::static_pointer_cast<ComPtr<ID3D11ShaderResourceView>>(made));
}

void D3d11Backend::release_texture(TextureHandle handle) noexcept {
    if (handle.id == 0 || handle.id > texture_used_.size() || !texture_used_[handle.id - 1]) return;
    // The number can be given out again at once: the draws that used it are queued before this.
    texture_used_[handle.id - 1] = false;
    for (auto& c : composed_)
        if (c.used && c.texture == handle) c.used = false;
    try {
        post([this, id = handle.id] {
            submit();
            textures_[id - 1].Reset();
        });
    } catch (...) {
        // The drawing thread has failed, and the next call that can says so.
    }
}

}  // namespace

std::unique_ptr<Backend> make_d3d11_backend(bool warp, bool anisotropic, const std::filesystem::path& shader_cache, int scale,
                                            PixelShaders shaders) {
    return std::make_unique<D3d11Backend>(warp, anisotropic, shader_cache, scale, shaders);
}

}  // namespace ezy::gc::gx
