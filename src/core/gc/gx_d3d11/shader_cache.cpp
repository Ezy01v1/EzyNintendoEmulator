#include "gc/gx_d3d11/shader_cache.hpp"

#include <windows.h>

#include <d3dcompiler.h>

#include <array>
#include <cstring>
#include <iterator>
#include <system_error>

namespace ezy::gc::gx::d3d11 {
namespace {
constexpr std::array<char, 8> kMagic{'E', 'Z', 'Y', 'G', 'X', 'P', 'S', '1'};
constexpr std::uint32_t kMaxBytecode = 1024 * 1024;
constexpr std::uintmax_t kMaxFile = 64 * 1024 * 1024;

struct Record {
    std::uint64_t key[2];
    std::uint64_t checksum;
    std::uint64_t size;
};
static_assert(sizeof(Record) == 32);

std::uint64_t fnv(std::uint64_t hash, std::span<const std::uint8_t> bytes) {
    for (const auto b : bytes) hash = (hash ^ b) * 1099511628211ull;
    return hash;
}
std::uint64_t checksum(std::span<const std::uint8_t> bytes) { return fnv(14695981039346656037ull, bytes); }
}  // namespace

ShaderCache::Key ShaderCache::key_of(std::string_view hlsl) {
    const std::span bytes(reinterpret_cast<const std::uint8_t*>(hlsl.data()), hlsl.size());
    // Two different starting values, with everything else that decides the bytecode.
    return {fnv(14695981039346656037ull ^ D3D_COMPILER_VERSION, bytes), fnv(0x9E3779B97F4A7C15ull + hlsl.size(), bytes)};
}

ShaderCache::ShaderCache(const std::filesystem::path& path) {
    std::error_code ignored;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ignored);
    std::uintmax_t good = 0;
    const auto size = std::filesystem::file_size(path, ignored);
    if (!ignored && size <= kMaxFile) {
        std::ifstream in(path, std::ios::binary);
        std::array<char, 8> magic{};
        if (in.read(magic.data(), magic.size()) && magic == kMagic) {
            good = magic.size();
            Record r;
            while (in.read(reinterpret_cast<char*>(&r), sizeof r) && r.size > 0 && r.size <= kMaxBytecode) {
                std::vector<std::uint8_t> code(static_cast<std::size_t>(r.size));
                if (!in.read(reinterpret_cast<char*>(code.data()), static_cast<std::streamsize>(code.size())) ||
                    checksum(code) != r.checksum)
                    break;
                entries_.insert_or_assign(Key{r.key[0], r.key[1]}, std::move(code));
                good += sizeof r + r.size;
            }
        }
    }
    if (good) {
        if (good != size) std::filesystem::resize_file(path, good, ignored);
        out_.open(path, std::ios::binary | std::ios::app);
    } else {
        out_.open(path, std::ios::binary | std::ios::trunc);
        out_.write(kMagic.data(), kMagic.size());
        out_.flush();
    }
}

void ShaderCache::add(Key key, std::span<const std::uint8_t> bytecode) {
    if (bytecode.empty() || bytecode.size() > kMaxBytecode ||
        !entries_.try_emplace(key, bytecode.begin(), bytecode.end()).second)
        return;
    const Record r{{key.first, key.second}, checksum(bytecode), bytecode.size()};
    out_.write(reinterpret_cast<const char*>(&r), sizeof r);
    out_.write(reinterpret_cast<const char*>(bytecode.data()), static_cast<std::streamsize>(bytecode.size()));
    out_.flush();
}

}  // namespace ezy::gc::gx::d3d11
