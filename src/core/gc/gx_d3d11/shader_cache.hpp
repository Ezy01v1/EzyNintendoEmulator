#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace ezy::gc::gx::d3d11 {

// Compiled pixel shaders kept between runs. Compiling one takes 10-20 ms, a visible stall when
// a race first needs it.
//
// An entry is found by a 128-bit hash of the exact HLSL and the compiler's version, so a change
// to the generator simply stops matching. The file is a header and then one record per shader,
// appended as each is compiled. Reading stops at the first record that is cut short or does not
// match its checksum, and what follows is dropped. No failure here is an error for the caller:
// at worst nothing is remembered.
class ShaderCache {
public:
    using Key = std::pair<std::uint64_t, std::uint64_t>;
    [[nodiscard]] static Key key_of(std::string_view hlsl);

    // Reads `path` (which may not exist yet) and keeps it open for appending.
    explicit ShaderCache(const std::filesystem::path& path);

    [[nodiscard]] const std::map<Key, std::vector<std::uint8_t>>& entries() const { return entries_; }
    void add(Key key, std::span<const std::uint8_t> bytecode);

private:
    std::map<Key, std::vector<std::uint8_t>> entries_;
    std::ofstream out_;
};

}  // namespace ezy::gc::gx::d3d11
