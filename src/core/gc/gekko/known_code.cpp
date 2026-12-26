#include "gc/gekko/known_code.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <fstream>
#include <system_error>

namespace ezy::gc {

namespace {
constexpr std::array<char, 8> kMagic{'E', 'Z', 'Y', 'C', 'O', 'D', 'E', '1'};
constexpr std::uint64_t kMostBlocks = 1u << 20;
constexpr std::uint32_t kRamEnd = 0x14000000u;  // the Wii's
constexpr std::uint16_t kMostWords = 64;

std::uint64_t mix(std::uint64_t hash, std::uint64_t value) {
    return std::rotl((hash ^ value) * 0x9E3779B97F4A7C15ull, 29) * 0xBF58476D1CE4E5B9ull;
}
}  // namespace

std::uint64_t code_hash(const std::uint8_t* code, unsigned words) {
    std::uint64_t hash = words;
    for (; words >= 2; words -= 2, code += 8) {
        std::uint64_t two;
        std::memcpy(&two, code, 8);
        hash = mix(hash, two);
    }
    if (words) {
        std::uint32_t one;
        std::memcpy(&one, code, 4);
        hash = mix(hash, one);
    }
    return hash ^ hash >> 32;
}

std::vector<KnownBlock> load_known_code(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::array<char, 8> magic{};
    std::uint64_t count = 0;
    if (!file.read(magic.data(), magic.size()) || magic != kMagic) return {};
    if (!file.read(reinterpret_cast<char*>(&count), sizeof count) || count > kMostBlocks) return {};
    std::vector<KnownBlock> blocks(static_cast<std::size_t>(count));
    if (!file.read(reinterpret_cast<char*>(blocks.data()), static_cast<std::streamsize>(blocks.size() * sizeof(KnownBlock)))) return {};
    for (const auto& b : blocks) {
        if ((b.physical & 3) || b.words == 0 || b.words > kMostWords || b.split > 1 || b.physical > kRamEnd - 4u * b.words) return {};
    }
    return blocks;
}

bool save_known_code(const std::filesystem::path& path, const std::vector<KnownBlock>& blocks) {
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    auto part = path;
    part += ".part";
    {
        std::ofstream file(part, std::ios::binary | std::ios::trunc);
        const std::uint64_t count = blocks.size();
        file.write(kMagic.data(), kMagic.size());
        file.write(reinterpret_cast<const char*>(&count), sizeof count);
        file.write(reinterpret_cast<const char*>(blocks.data()), static_cast<std::streamsize>(blocks.size() * sizeof(KnownBlock)));
        file.close();
        if (!file) {
            std::filesystem::remove(part, ec);
            return false;
        }
    }
    std::filesystem::rename(part, path, ec);
    return !ec;
}

}  // namespace ezy::gc
