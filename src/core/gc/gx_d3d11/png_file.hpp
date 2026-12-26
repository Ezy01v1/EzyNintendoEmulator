#pragma once

#include <filesystem>
#include <optional>
#include <span>

#include "gc/gx/texture_pack.hpp"

namespace ezy::gc::gx {

// Through the codecs that come with Windows (WIC), on any thread. The picture as it is in the file,
// with its transparency, in one level.
[[nodiscard]] std::optional<PackPicture> read_png(const std::filesystem::path& path);
// 0xAABBGGRR texels. Replaces the file whole.
bool write_png(const std::filesystem::path& path, int width, int height, std::span<const std::uint32_t> rgba);

}  // namespace ezy::gc::gx
