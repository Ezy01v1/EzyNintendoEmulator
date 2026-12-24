#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <vector>

// Image files through the codecs that come with Windows (WIC): covers and the pictures of
// the save slots.
namespace ezy::frontend {

struct Picture {
    int width = 0, height = 0;
    std::vector<std::uint32_t> argb;
};

// PNG, JPG, BMP and whatever else Windows opens, shrunk to fit max_side. Empty if the file is
// missing or is not an image.
[[nodiscard]] std::optional<Picture> read_picture(const std::filesystem::path& path, int max_side = 1024);

// Opaque: the alpha channel is dropped. Goes through a temporary file.
bool write_png(const std::filesystem::path& path, int width, int height, std::span<const std::uint32_t> argb);

}  // namespace ezy::frontend
