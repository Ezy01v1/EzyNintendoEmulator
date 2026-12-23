#include <algorithm>

#include "gc/gx/backend.hpp"

#include <array>
#include <cstring>
#include <utility>

namespace ezy::gc::gx {

namespace {
template <std::size_t Coords>
void pack(std::uint8_t* to, std::span<const ClipVertex> vertices) {
    constexpr auto stride = packed_stride(Coords);
    for (const auto& v : vertices) {
        std::memcpy(to, &v, stride);
        to += stride;
    }
}
constexpr auto kPack = []<std::size_t... I>(std::index_sequence<I...>) {
    return std::array{&pack<I>...};
}(std::make_index_sequence<9>{});
}  // namespace

void pack_vertices(std::span<const ClipVertex> vertices, unsigned coords, std::uint8_t* out) {
    kPack[std::min(coords, 8u)](out, vertices);
}

void Backend::draw_packed(const DrawState& state, std::span<const std::uint8_t> vertices,
                          std::span<const std::uint32_t> indices) {
    const auto stride = packed_stride(state.pixel.texgens);
    std::vector<ClipVertex> whole(vertices.size() / stride);
    for (std::size_t i = 0; i < whole.size(); ++i) std::memcpy(&whole[i], vertices.data() + i * stride, stride);
    draw_indexed(state, whole, indices);
}

Backend::~Backend() = default;

void NullBackend::draw(const DrawState&, std::span<const ClipVertex> triangles) {
    ++draws_;
    triangles_ += triangles.size() / 3;
}

void NullBackend::clear(Rect, std::uint32_t, std::uint32_t, bool, bool, bool) { ++clears_; }

void NullBackend::read_color(Rect, std::span<std::uint32_t> rgba) { std::fill(rgba.begin(), rgba.end(), 0xFF000000u); }

void NullBackend::read_depth(Rect, std::span<std::uint32_t> z24) { std::fill(z24.begin(), z24.end(), 0u); }

TextureHandle NullBackend::texture(const TextureKey&, int, int, std::span<const std::uint32_t>) {
    return TextureHandle{next_texture_++};
}

std::unique_ptr<Backend> make_null_backend() { return std::make_unique<NullBackend>(); }

}  // namespace ezy::gc::gx
