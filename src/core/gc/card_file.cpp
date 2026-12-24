#include "gc/card_file.hpp"

#include <fstream>
#include <iostream>
#include <iterator>
#include <system_error>

#include "gc/disc.hpp"
#include "gc/exi.hpp"
#include "gc/memory_card.hpp"

namespace ezy::gc {

std::filesystem::path CardFile::beside(const std::filesystem::path& disc) {
    return std::filesystem::path(disc).replace_extension(".card.raw");
}

std::optional<std::vector<std::uint8_t>> CardFile::load(const Disc& disc) const {
    std::error_code error;
    if (!std::filesystem::exists(path_, error) && !error) {
        // BI2's country code: 0 Japan, 1 USA, 2 PAL.
        const auto country = disc.header().subspan(Disc::kBi2Offset + 0x18, 4);
        const bool japanese = !(country[0] | country[1] | country[2] | country[3]);
        return MemoryCard::formatted(Exi::host_rtc(), japanese);
    }
    std::ifstream file(path_, std::ios::binary);
    std::vector<std::uint8_t> image(std::istreambuf_iterator<char>(file), {});
    if (file.bad() || !MemoryCard::valid_size(image.size())) {
        std::cerr << "Warning: " << path_.string() << " cannot be read as a memory card (" << image.size()
                  << " bytes); running without a card.\n";
        return std::nullopt;
    }
    return image;
}

void CardFile::update(const MemoryCard& card, bool now) {
    if (card.writes() != seen_) {
        seen_ = card.writes();
        quiet_ = 0;
    }
    if (seen_ == saved_) return;
    if (!now && ++quiet_ < kQuietFields) return;
    if (save(card)) saved_ = seen_;
    else quiet_ = 0;  // try again later
}

bool CardFile::save(const MemoryCard& card) {
    std::filesystem::path written = path_;
    written += ".tmp";
    {
        std::ofstream file(written, std::ios::binary | std::ios::trunc);
        const auto image = card.image();
        file.write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size()));
        file.close();
        if (!file) {
            std::cerr << "Could not write " << written.string() << '\n';
            return false;
        }
    }
    std::error_code error;
    if (!backed_up_ && std::filesystem::exists(path_, error)) {
        std::filesystem::path backup = path_;
        backup += ".bak";
        std::filesystem::copy_file(path_, backup, std::filesystem::copy_options::overwrite_existing, error);
        if (error) std::cerr << "Could not write " << backup.string() << ": " << error.message() << '\n';
    }
    std::filesystem::rename(written, path_, error);
    if (error) {
        std::cerr << "Could not replace " << path_.string() << ": " << error.message() << '\n';
        return false;
    }
    backed_up_ = true;
    return true;
}

}  // namespace ezy::gc
