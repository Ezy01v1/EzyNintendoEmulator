#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <vector>

namespace ezy::gc {

class Disc;
class MemoryCard;

// Keeps a memory card in a file. The file is written a second after the game stops writing to
// the card, so what it does in one save goes together, and replaced whole, so that a crash
// never leaves half of it. What it held when the game started stays beside it as .bak.
class CardFile {
public:
    // Where a disc's card goes: beside it, "<disc>.card.raw".
    [[nodiscard]] static std::filesystem::path beside(const std::filesystem::path& disc);

    explicit CardFile(std::filesystem::path path) : path_(std::move(path)) {}
    // The card in the file, or a new one, formatted for the disc's region, if there is no file.
    // Nothing (the reason on stderr) if what is there is not a card: it is left alone.
    [[nodiscard]] std::optional<std::vector<std::uint8_t>> load(const Disc& disc) const;

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

    // Call once a field. `now`: do not wait for the game to stop writing.
    void update(const MemoryCard& card, bool now = false);

private:
    static constexpr int kQuietFields = 60;
    bool save(const MemoryCard& card);

    std::filesystem::path path_;
    std::uint64_t seen_ = 0, saved_ = 0;  // MemoryCard::writes()
    int quiet_ = 0;
    bool backed_up_ = false;
};

}  // namespace ezy::gc
