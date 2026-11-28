#include <algorithm>

#include "gc/gx/backend.hpp"

namespace ezy::gc::gx {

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
