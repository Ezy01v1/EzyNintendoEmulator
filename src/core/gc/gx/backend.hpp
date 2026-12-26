#pragma once

#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <atomic>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "gc/gx/pixel_key.hpp"
#include "gc/gx/profile.hpp"

namespace ezy::gc::gx {

// The embedded frame buffer (EFB) the GX draws into: 640x528 pixels (Dolphin's EFB_WIDTH and
// EFB_HEIGHT).
inline constexpr int kEfbWidth = 640, kEfbHeight = 528;

struct TextureCopy;                    // efb_encode.hpp
enum class EfbCopyFormat : std::uint8_t;
enum class TextureFormat : std::uint8_t;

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

// The same without the texture coordinates a draw does not read: only the first `coords`, at
// most 8. A backend's vertex buffer holds them like this.
constexpr std::size_t packed_stride(unsigned coords) {
    return offsetof(ClipVertex, tex) + std::min(coords, 8u) * sizeof(ClipVertex::tex[0]);
}
void pack_vertices(std::span<const ClipVertex> vertices, unsigned coords, std::uint8_t* out);
inline void pack_vertices(std::span<const ClipVertex> vertices, unsigned coords, std::vector<std::uint8_t>& out) {
    out.resize(vertices.size() * packed_stride(coords));
    pack_vertices(vertices, coords, out.data());
}

struct TextureKey {
    std::uint32_t address = 0, image = 0, palette = 0;
    std::uint64_t content = 0;
    unsigned levels = 1;
    bool operator==(const TextureKey&) const = default;
};
struct PackPicture;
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
// destination factor. `SrcAlpha` is the TEV's 8-bit alpha (the shader's second output), not
// the 6-bit alpha an RGBA6 EFB stores.
enum class BlendFactor : std::uint8_t { Zero, One, Color, InvColor, SrcAlpha, InvSrcAlpha, DstAlpha, InvDstAlpha };
// The EFB pixel format (BP 0x43 bits 0-2, BPMemory.h PixelFormat).
enum class EfbFormat : std::uint8_t { RGB8_Z24, RGBA6_Z24, RGB565_Z16, Z24, Y8, U8, V8, YUV420 };

// The GX viewport in EFB pixels (Task 3 derives it from XF 0x101A-0x101F); depth in [0, 1].
struct DrawViewport {
    float x = 0, y = 0, width = static_cast<float>(kEfbWidth), height = static_cast<float>(kEfbHeight);
    float min_depth = 0, max_depth = 1;
    bool operator==(const DrawViewport&) const = default;
};
struct DepthState {
    bool enable = false;
    CompareFunc func = CompareFunc::Always;
    bool update = false;
    bool operator==(const DepthState&) const = default;
};
// The host blend from BP 0x41/0x42/0x43/0xF3, as Dolphin's BlendingState::Generate (see
// draw_state.hpp): blending with separate colour and alpha factors (subtract: dst - src), or a
// logic op on the integer colour (BP 0x41 bits 12-15, never NoOp, which only masks writes).
struct BlendState {
    bool enable = false, subtract = false, subtract_alpha = false;
    BlendFactor src = BlendFactor::One, dst = BlendFactor::Zero;
    BlendFactor src_alpha = BlendFactor::One, dst_alpha = BlendFactor::Zero;
    bool logic_op = false;
    std::uint8_t logic_mode = 3;  // 3 = copy
    bool color_update = true, alpha_update = true;
    bool operator==(const BlendState&) const = default;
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

// How wide lines and points are (BP 0x22, and the texture coordinates BP 0x30 + 2n changes
// across them). The GPU gets them as triangles (gx::widen).
struct LineStyle {
    struct Size {
        float pixels = 0;            // the side of a point, or the width of a line
        float texture = 0;           // what the coordinate grows from one side to the other
        std::uint8_t coordinates = 0;  // which texture coordinates do
        bool operator==(const Size&) const = default;
    } line, point;
    float width = 1, height = 1;  // the viewport
    bool operator==(const LineStyle&) const = default;
};

// Everything a draw needs besides its vertices. The defaults draw colour 0 unblended,
// untextured and without depth into the whole EFB. `textures` and `samplers` are by texture map
// (the stages' texmap); a stage that samples needs its texture bound.
struct DrawState {
    DrawViewport viewport;
    // If the depth range is wider than the buffer's, the viewport's is all of it and the
    // vertices are moved instead (gx::stretch_depth): z' = scale * z + offset * w.
    float depth_scale = 1, depth_offset = 0;
    LineStyle lines;
    Rect scissor{0, 0, kEfbWidth, kEfbHeight};
    DepthState depth;
    BlendState blend;
    std::array<TextureHandle, 8> textures{};
    std::array<TextureSampler, 8> samplers{};
    PixelShaderKey pixel;
    PixelConstants constants;
    EfbFormat efb_format = EfbFormat::RGB8_Z24;
    bool operator==(const DrawState&) const = default;
};

// A picture on the GPU: an R8G8B8A8 texture with a keyed mutex (key 0) behind a DXGI shared
// handle. The handle stays valid, for the same texture, until a picture of another size.
struct SharedPicture {
    void* handle = nullptr;
    int width = 0, height = 0;
    std::uint64_t id = 0;  // differs between copies
    std::uint64_t work = 0;  // what still draws it: Backend::finished()
};

// The graphics device behind the GX (design, "Piezas": interfaz GxBackend). The core
// (ezy_gc) only knows this interface; the Direct3D 11 one lives in ezy_gc_d3d11. Any failure
// throws BackendError.
class Backend {
public:
    Profile profile;
    // The producer owns these buffers. EFB reads always complete before the
    // next copy, so sized spans may reuse the largest allocation seen.
    std::vector<std::uint32_t> readback_pixels, filtered_texels;
    virtual ~Backend();

    // With a drawing thread, only it calls draw(), and everything else comes from the producer.
    // `post` runs work on the drawing thread after all that was queued before, and gives its
    // number; `wait` returns when that number, or 0 for everything so far, is done. A backend
    // that does not use them for every call says so: the caller then waits before each.
    using Work = std::function<void()>;
    struct Queue {
        std::function<std::uint64_t(Work)> post;
        std::function<void(std::uint64_t)> wait;
        std::function<bool(std::uint64_t)> finished;
    };
    void set_queue(Queue queue) { queue_ = std::move(queue); }
    // Of the work with that number (0: none).
    [[nodiscard]] bool finished(std::uint64_t number) const { return !number || !queue_.finished || queue_.finished(number); }
    void finish(std::uint64_t number) const { if (number) wait(number); }
    [[nodiscard]] virtual bool queues_calls() const { return false; }

    // Draws a list of triangles (3 vertices each) into the EFB.
    virtual void draw(const DrawState& state, std::span<const ClipVertex> triangles) = 0;
    // The same triangles as indices of `vertices`.
    virtual void draw_indexed(const DrawState& state, std::span<const ClipVertex> vertices,
                              std::span<const std::uint32_t> indices) {
        std::vector<ClipVertex> triangles;
        triangles.reserve(indices.size());
        for (const auto i : indices) triangles.push_back(vertices[i]);
        draw(state, triangles);
    }
    // The same with packed vertices, of the state's number of coordinates (pixel.texgens).
    virtual void draw_packed(const DrawState& state, std::span<const std::uint8_t> vertices,
                             std::span<const std::uint32_t> indices);
    // Clears the pixels of `rect` only: the colour's RGB if `color`, its alpha if `alpha`, the
    // depth if `depth`. `rgba` is 0xAABBGGRR, `z` 24 bits.
    virtual void clear(Rect rect, std::uint32_t rgba, std::uint32_t z, bool color, bool alpha, bool depth) = 0;
    // Reads `rect` back (row by row, top first) as 0xAABBGGRR / 24-bit depth. The span holds
    // exactly width * height values and the rectangle lies inside the EFB.
    virtual void read_color(Rect rect, std::span<std::uint32_t> rgba) = 0;
    virtual void read_depth(Rect rect, std::span<std::uint32_t> z24) = 0;
    // One EFB pixel (color or depth, as above) as it is after what was drawn so far, without making
    // anybody wait: `out` gets it later, with kPixelReady set. False if that is not supported.
    static constexpr std::uint64_t kPixelReady = std::uint64_t{1} << 32;
    virtual bool fetch_pixel(int /*x*/, int /*y*/, bool /*depth*/, std::shared_ptr<std::atomic<std::uint64_t>> /*out*/) {
        return false;
    }
    // A texture sampler may borrow a contiguous snapshot until the next backend
    // operation. Otherwise fill the caller's exact-size scratch buffer as usual.
    virtual std::span<const std::uint32_t> read_texture_pixels(Rect rect, bool depth,
                                                             std::span<std::uint32_t> scratch) {
        if (depth) read_depth(rect, scratch);
        else read_color(rect, scratch);
        return scratch;
    }
    // Optional packed EFB read. On success writes Y0 U Y1 V per pixel pair to
    // the start of each output row. False leaves the destination untouched.
    virtual bool read_xfb(Rect, std::span<std::uint8_t>, std::uint32_t, float, float, std::uint32_t) {
        return false;
    }
    // Optional EFB copies that stay on the GPU (deferred_copies.hpp). begin_* captures the EFB as
    // it is now and returns a ticket without waiting, or 0 if unsupported. The image holds one
    // 32-bit value per element: for the XFB, Y0 U Y1 V per pixel pair of each source row
    // (src.width / 2 x src.height); for a texture, the texels of sample_texture_copy.
    virtual std::uint32_t begin_xfb_copy(Rect, float /*gamma*/, std::uint32_t /*filter_sum*/) { return 0; }
    virtual std::uint32_t begin_texture_copy(const TextureCopy&, Rect) { return 0; }
    // The image will be read, though not yet: fetch it without making anybody wait here.
    virtual void prefetch_copy(std::uint32_t /*ticket*/) {}
    // Whether read_copy() would not wait. A backend that cannot tell says no.
    [[nodiscard]] virtual bool copy_fetched(std::uint32_t /*ticket*/) const { return false; }
    // Waits for the image, rows top first and tightly packed.
    virtual void read_copy(std::uint32_t /*ticket*/, std::span<std::uint32_t>) {
        throw BackendError("this backend has no deferred copies");
    }
    // The texture that decoding the encoded copy as `format` gives, both of the same texel size.
    // The ticket owns it: do not pass it to release_texture.
    virtual TextureHandle copy_texture(std::uint32_t /*ticket*/, EfbCopyFormat, TextureFormat /*format*/, int /*w*/,
                                       int /*h*/) {
        return {};
    }
    // The same for a texture made of several copies of one format, each a rectangle of one level.
    // Not theirs: pass it to release_texture. Id 0 if that is not supported. `base`: a texture() of
    // the same size and levels that has what no copy covers, of the console's size then.
    struct CopyPart {
        std::uint32_t ticket = 0;
        unsigned level = 0;
        int x = 0, y = 0;  // of the level's texels
    };
    virtual TextureHandle compose_texture(std::span<const CopyPart>, EfbCopyFormat, TextureFormat /*format*/, int /*w*/,
                                          int /*h*/, unsigned /*levels*/, TextureHandle /*base*/ = {}) {
        return {};
    }
    // Decodes the first `height` rows of an XFB copy to RGB, as Vi::xfb_image does, in a texture
    // another device of this process can open. An empty picture if that is not supported. It may
    // still be on its way (SharedPicture::work).
    virtual SharedPicture show_copy(std::uint32_t /*ticket*/, int /*height*/) { return {}; }
    // No queued draw may still use the ticket's texture.
    virtual void release_copy(std::uint32_t /*ticket*/) noexcept {}
    // Creates a texture from key.levels tightly packed mip levels, starting at w x h.
    // Each level is in row order with 0xAABBGGRR texels.
    virtual TextureHandle texture(const TextureKey& key, int w, int h, std::span<const std::uint32_t> rgba8) = 0;
    virtual void release_texture(TextureHandle) noexcept {}
    // A picture of a texture pack on the GPU, or nothing if it cannot be. On any thread, at any time.
    virtual std::shared_ptr<void> make_pack_texture(const PackPicture&) { return {}; }
    // How many bytes of them it can hold and still have room for the game.
    [[nodiscard]] virtual std::size_t pack_budget() const { return std::size_t{1} << 30; }
    // That picture as a texture to draw with. It can be added more than once.
    virtual TextureHandle add_pack_texture(const std::shared_ptr<void>&) { return {}; }

protected:
    std::uint64_t post(Work work) {
        if (queue_.post) return queue_.post(std::move(work));
        work();
        return 0;
    }
    void wait(std::uint64_t number = 0) const {
        if (queue_.wait) queue_.wait(number);
    }

private:
    Queue queue_;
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
