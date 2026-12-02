#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>

namespace ezy::gc::gx {

// The embedded frame buffer (EFB) the GX draws into: 640x528 pixels (Dolphin's EFB_WIDTH and
// EFB_HEIGHT).
inline constexpr int kEfbWidth = 640, kEfbHeight = 528;

// A failure of the graphics device (device creation, a resource, a shader, a readback). It is
// not a BusError: it is the PC's GPU that failed, not a guest access, so it reaches the runner
// and ezyemu as a plain std::runtime_error.
class BackendError : public std::runtime_error {
public:
    explicit BackendError(const std::string& what) : std::runtime_error(what) {}
};

// A rectangle of EFB pixels: x, y of the top-left pixel, then the size. Rows run top to bottom.
struct Rect {
    int x = 0, y = 0, width = 0, height = 0;
    bool operator==(const Rect&) const = default;
};

// Colours: every std::uint32_t colour that crosses this interface (clear, read_color, texture)
// is RGBA8 in memory order, R in the low byte: 0xAABBGGRR. It is the byte order of Direct3D's
// R8G8B8A8_UNORM and of gx::LoadedVertex's colours, so nothing is swizzled on the way.
//
// Depth: a 24-bit unsigned value, 0 to 0xFFFFFF (the GX's Z24; 0x51 is the clear value).

// A vertex after the transform (Task 3): position in clip space (x, y, z, w), the two colour
// channels as RGBA floats in [0, 1], and eight texture coordinates (s, t, q).
struct ClipVertex {
    float pos[4];
    float color[2][4];
    float tex[8][3];
};

struct TextureKey {
    std::uint32_t address = 0, image = 0, palette = 0;
    std::uint64_t content = 0;
    unsigned levels = 1;
    bool operator==(const TextureKey&) const = default;
};
// Task 5 fills in the TEV and pixel pipeline.
struct PixelShaderKey {
    bool operator==(const PixelShaderKey&) const = default;
};
// A texture the backend created; id 0 is "no texture".
struct TextureHandle {
    std::uint32_t id = 0;
    bool operator==(const TextureHandle&) const = default;
};

// The GX's comparison functions, in the hardware's order (BPMemory.h CompareMode: depth and
// alpha tests).
enum class CompareFunc : std::uint8_t { Never, Less, Equal, LessEqual, Greater, NotEqual, GreaterEqual, Always };
// The GX blend factors in the hardware's order (BPMemory.h SrcBlendFactor/DstBlendFactor).
// `Color`/`InvColor` are the destination colour as a source factor and the source colour as a
// destination factor.
enum class BlendFactor : std::uint8_t { Zero, One, Color, InvColor, SrcAlpha, InvSrcAlpha, DstAlpha, InvDstAlpha };
// What BP 0x41 (blend mode) selects: no blending, blending, a logic op, or subtraction.
enum class BlendMode : std::uint8_t { None, Blend, LogicOp, Subtract };
// The EFB pixel format (BP 0x43 bits 0-2, BPMemory.h PixelFormat).
enum class EfbFormat : std::uint8_t { RGB8_Z24, RGBA6_Z24, RGB565_Z16, Z24, Y8, U8, V8, YUV420 };

// The GX viewport in EFB pixels (Task 3 derives it from XF 0x101A-0x101F); depth in [0, 1].
struct DrawViewport {
    float x = 0, y = 0, width = static_cast<float>(kEfbWidth), height = static_cast<float>(kEfbHeight);
    float min_depth = 0, max_depth = 1;
};
struct DepthState {
    bool enable = false;
    CompareFunc func = CompareFunc::Always;
    bool update = false;
};
struct BlendState {
    BlendMode mode = BlendMode::None;
    BlendFactor src = BlendFactor::One, dst = BlendFactor::Zero;
    std::uint8_t logic_op = 3;  // BP 0x41 bits 12-15; 3 = copy
    bool color_update = true, alpha_update = true;
};

enum class TextureWrap : std::uint8_t { Clamp, Repeat, Mirror };
struct TextureSampler {
    TextureWrap s = TextureWrap::Clamp, t = TextureWrap::Clamp;
    bool min_linear = false, mag_linear = false;
    bool mip_linear = false;
    int lod_bias = 0;  // 1/32 LOD
    unsigned min_lod = 0, max_lod = 0;  // 1/16 LOD
    auto operator<=>(const TextureSampler&) const = default;
};

// Temporary colour preview before TEV. The coordinate scales convert generated S,T to
// normalized D3D11 coordinates, with Q kept for projective sampling.
struct TexturePreview {
    int unit = -1;
    unsigned coordinate = 0;
    float scale_s = 1, scale_t = 1;
};

// Everything a draw needs besides its vertices. Tasks 3-5 fill in the parts they own; the
// defaults draw unblended, untextured and without depth into the whole EFB.
struct DrawState {
    DrawViewport viewport;
    Rect scissor{0, 0, kEfbWidth, kEfbHeight};
    DepthState depth;
    BlendState blend;
    std::array<TextureHandle, 8> textures{};
    std::array<TextureSampler, 8> samplers{};
    TexturePreview texture_preview;
    PixelShaderKey pixel;
    EfbFormat efb_format = EfbFormat::RGB8_Z24;
};

// The graphics device behind the GX (design, "Piezas": interfaz GxBackend). The core
// (ezy_gc) only knows this interface; the Direct3D 11 one lives in ezy_gc_d3d11. Any failure
// throws BackendError.
class Backend {
public:
    virtual ~Backend();

    // Draws a list of triangles (3 vertices each) into the EFB.
    virtual void draw(const DrawState& state, std::span<const ClipVertex> triangles) = 0;
    // Clears the pixels of `rect` only: the colour's RGB if `color`, its alpha if `alpha`, the
    // depth if `depth`. `rgba` is 0xAABBGGRR, `z` 24 bits.
    virtual void clear(Rect rect, std::uint32_t rgba, std::uint32_t z, bool color, bool alpha, bool depth) = 0;
    // Reads `rect` back (row by row, top first) as 0xAABBGGRR / 24-bit depth. The span holds
    // exactly width * height values and the rectangle lies inside the EFB.
    virtual void read_color(Rect rect, std::span<std::uint32_t> rgba) = 0;
    virtual void read_depth(Rect rect, std::span<std::uint32_t> z24) = 0;
    // Creates a texture from key.levels tightly packed mip levels, starting at w x h.
    // Each level is in row order with 0xAABBGGRR texels.
    virtual TextureHandle texture(const TextureKey& key, int w, int h, std::span<const std::uint32_t> rgba8) = 0;
    virtual void release_texture(TextureHandle) noexcept {}
};

// A backend that draws nothing: it counts the draws and triangles, every read gives opaque
// black (0xFF000000) and depth 0, clears are counted and do nothing. Only for tests that do
// not render, and the default of a GxFifo or GameCube built without a backend: never a
// stand-in for drawing.
class NullBackend final : public Backend {
public:
    void draw(const DrawState& state, std::span<const ClipVertex> triangles) override;
    void clear(Rect rect, std::uint32_t rgba, std::uint32_t z, bool color, bool alpha, bool depth) override;
    void read_color(Rect rect, std::span<std::uint32_t> rgba) override;
    void read_depth(Rect rect, std::span<std::uint32_t> z24) override;
    TextureHandle texture(const TextureKey& key, int w, int h, std::span<const std::uint32_t> rgba8) override;

    [[nodiscard]] std::uint64_t draws() const { return draws_; }
    [[nodiscard]] std::uint64_t triangles() const { return triangles_; }
    [[nodiscard]] std::uint64_t clears() const { return clears_; }

private:
    std::uint64_t draws_ = 0, triangles_ = 0, clears_ = 0;
    std::uint32_t next_texture_ = 1;
};

[[nodiscard]] std::unique_ptr<Backend> make_null_backend();

}  // namespace ezy::gc::gx

template <>
struct std::hash<ezy::gc::gx::PixelShaderKey> {
    std::size_t operator()(const ezy::gc::gx::PixelShaderKey&) const noexcept { return 0; }
};
