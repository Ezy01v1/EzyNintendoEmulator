#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

namespace ezy::gc {

// A block of code a game has run: where it starts in MEM1, how many instructions it has and a
// hash of them. Games run the same ones every time, so they can be translated beforehand.
struct KnownBlock {
    std::uint32_t physical = 0;
    std::uint16_t words = 0;
    std::uint16_t split = 0;  // 1: it ends before the first instruction that needs a unit
    std::uint64_t hash = 0;
    bool operator==(const KnownBlock&) const = default;
};
static_assert(sizeof(KnownBlock) == 16);

// Of `words` instructions as they are in MEM1.
[[nodiscard]] std::uint64_t code_hash(const std::uint8_t* code, unsigned words);

// Empty if there is no such file or it is not whole.
[[nodiscard]] std::vector<KnownBlock> load_known_code(const std::filesystem::path& path);
// Replaces the file whole. False if it could not.
bool save_known_code(const std::filesystem::path& path, const std::vector<KnownBlock>& blocks);

}  // namespace ezy::gc
