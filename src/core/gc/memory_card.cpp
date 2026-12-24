#include "gc/memory_card.hpp"

#include <algorithm>
#include <bit>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace ezy::gc {

namespace {

enum Command : std::uint8_t {
    kId = 0x00, kRead = 0x52, kSetInterrupt = 0x81, kStatus = 0x83, kMakerId = 0x85, kClearStatus = 0x89,
    kEraseBlock = 0xF1, kProgram = 0xF2, kEraseAll = 0xF4
};
constexpr std::uint16_t kNintendo = 0xC221;
constexpr std::size_t kSystemBlocks = 5;

void put16(std::span<std::uint8_t> to, std::size_t at, std::uint16_t value) {
    to[at] = static_cast<std::uint8_t>(value >> 8);
    to[at + 1] = static_cast<std::uint8_t>(value);
}

// The sums of the 16-bit words in [from, to), and of their complements, stored at `at`.
void put_checksums(std::span<std::uint8_t> block, std::size_t from, std::size_t to, std::size_t at) {
    std::uint16_t sum = 0, inverse = 0;
    for (std::size_t i = from; i < to; i += 2) {
        const auto word = static_cast<std::uint16_t>(block[i] << 8 | block[i + 1]);
        sum = static_cast<std::uint16_t>(sum + word);
        inverse = static_cast<std::uint16_t>(inverse + (word ^ 0xFFFF));
    }
    put16(block, at, sum == 0xFFFF ? std::uint16_t{0} : sum);
    put16(block, at + 2, inverse == 0xFFFF ? std::uint16_t{0} : inverse);
}

// The bytes the console adds to its flash ID to make a card's serial, from the time it was
// formatted at.
std::array<std::uint8_t, 12> serial_key(std::uint64_t time) {
    const auto step = [&time] { return time = (time * 0x41C64E6Dull + 0x3039ull) >> 16; };
    std::array<std::uint8_t, 12> key;
    for (auto& byte : key) {
        byte = static_cast<std::uint8_t>(step());
        step();
        time &= 0x7FFF;
    }
    return key;
}

}  // namespace

bool MemoryCard::valid_size(std::size_t bytes) {
    return std::has_single_bit(bytes) && bytes >= 4 * kMegabit && bytes <= 128 * kMegabit;
}

std::vector<std::uint8_t> MemoryCard::formatted(std::uint32_t seconds_since_2000, bool japanese, std::uint32_t megabits) {
    std::vector<std::uint8_t> image(megabits * kMegabit, 0xFF);
    const auto block = [&](std::size_t index) { return std::span(image).subspan(index * kBlockSize, kBlockSize); };

    // The header: the serial, the time in ticks of 40.5 MHz, the SRAM's clock bias and language,
    // a video register, the slot, the size and the encoding.
    const auto header = block(0);
    std::fill_n(header.begin(), 0x26, std::uint8_t{0});
    const std::uint64_t time = seconds_since_2000 * std::uint64_t{40'500'000};
    constexpr std::string_view id = "EZYEMU CARD ";
    const auto key = serial_key(time);
    for (std::size_t i = 0; i < key.size(); ++i) header[i] = static_cast<std::uint8_t>(id[i] + key[i]);
    for (std::size_t i = 0; i < 8; ++i) header[0x0C + i] = static_cast<std::uint8_t>(time >> (56 - 8 * i));
    put16(header, 0x22, static_cast<std::uint16_t>(megabits));
    put16(header, 0x24, japanese ? 1 : 0);
    put_checksums(header, 0, 0x1FC, 0x1FC);

    for (const std::size_t copy : {1u, 2u}) {  // an empty directory
        const auto directory = block(copy);
        put16(directory, 0x1FFA, 0);  // its age: games write the older copy
        put_checksums(directory, 0, 0x1FFC, 0x1FFC);
    }
    for (const std::size_t copy : {3u, 4u}) {
        const auto table = block(copy);
        std::ranges::fill(table, std::uint8_t{0});
        put16(table, 6, static_cast<std::uint16_t>(image.size() / kBlockSize - kSystemBlocks));  // free
        put16(table, 8, static_cast<std::uint16_t>(kSystemBlocks - 1));                           // the last one used
        put_checksums(table, 4, kBlockSize, 0);
    }
    return image;
}

MemoryCard::MemoryCard(std::vector<std::uint8_t> image) : image_(std::move(image)) {
    if (!valid_size(image_.size())) throw std::invalid_argument("not the size of a memory card");
}

std::array<std::uint8_t, 12> MemoryCard::flash_id() const {
    std::uint64_t time = 0;
    for (std::size_t i = 0; i < 8; ++i) time = time << 8 | image_[0x0C + i];
    auto id = serial_key(time);
    for (std::size_t i = 0; i < id.size(); ++i) id[i] = static_cast<std::uint8_t>(image_[i] - id[i]);
    return id;
}

void MemoryCard::take_address(std::uint8_t byte) {
    switch (position_) {
        case 1: address_ = std::size_t{byte} << 17; break;
        case 2: address_ |= std::size_t{byte} << 9; break;
        case 3: address_ |= std::size_t{byte & 3u} << 7; break;
        case 4: address_ |= byte & 0x7Fu; break;
        default: break;
    }
}

std::uint8_t MemoryCard::exchange(std::uint8_t in) {
    std::uint8_t out = 0xFF;
    if (position_ == 0) {
        command_ = in;
        if (in == kClearStatus) status_ = static_cast<std::uint8_t>((status_ & ~(kEraseError | kProgramError)) | kReady);
    } else {
        switch (command_) {
            case kId:
                if (position_ >= 2) out = static_cast<std::uint8_t>(image_.size() / kMegabit >> (24 - 8 * ((position_ - 2) % 4)));
                break;
            case kRead:
                take_address(in);
                if (position_ >= 9) {
                    out = at_address();
                    next_in_page();
                }
                break;
            case kSetInterrupt:
                if (position_ == 1) interrupts_ = in != 0;
                break;
            case kStatus: out = status_; break;
            case kMakerId: out = static_cast<std::uint8_t>(position_ % 2 && position_ > 1 ? kNintendo : kNintendo >> 8); break;
            case kEraseBlock:
                if (position_ <= 2) take_address(in);
                break;
            case kProgram:
                take_address(in);
                if (position_ >= 5) program_[(position_ - 5) % kProgramBytes] = in;
                break;
            default: break;
        }
    }
    ++position_;
    return out;
}

bool MemoryCard::deselect() {
    const std::size_t bytes = std::exchange(position_, 0);
    switch (command_) {
        case kEraseBlock:
            if (bytes < 3) return false;
            std::fill_n(image_.begin() + static_cast<std::ptrdiff_t>(address_ & (image_.size() - 1) & ~(kBlockSize - 1)), kBlockSize,
                        std::uint8_t{0xFF});
            break;
        case kEraseAll:
            if (bytes < 3) return false;
            std::ranges::fill(image_, std::uint8_t{0xFF});
            break;
        case kProgram: {
            if (bytes < 6) return false;
            const std::size_t count = bytes - 5, first = count > kProgramBytes ? count - kProgramBytes : 0;
            for (std::size_t i = 0; i < count; ++i, next_in_page())
                if (i >= first) at_address() = program_[i % kProgramBytes];
            break;
        }
        default: return false;
    }
    command_ = kStatus;  // selecting it again without a command does not repeat this one
    ++writes_;
    status_ = static_cast<std::uint8_t>((status_ | kBusy) & ~kReady);
    return true;
}

bool MemoryCard::finish() {
    status_ = static_cast<std::uint8_t>((status_ | kReady) & ~kBusy);
    return interrupts_;
}

}  // namespace ezy::gc
