#include "n64/pif.hpp"

#include <algorithm>

namespace ezy::n64 {

namespace {

constexpr int kConnectedPorts = 1;  // one standard controller in port 0, with a Controller Pak
constexpr int kEepromChannel = 4;
constexpr std::size_t kPakBlock = 32;

// CRC-8 (polynomial 0x85) of a 32-byte Controller Pak block, as the controller answers it.
std::uint8_t pak_crc(std::span<const std::uint8_t> block) {
    unsigned crc = 0;
    for (std::size_t i = 0; i <= block.size(); ++i) {
        const unsigned byte = i < block.size() ? block[i] : 0;
        for (int bit = 7; bit >= 0; --bit) {
            const unsigned top = crc & 0x80;
            crc = ((crc << 1) | ((byte >> bit) & 1)) & 0xFF;
            if (top) crc ^= 0x85;
        }
    }
    return static_cast<std::uint8_t>(crc);
}

}  // namespace

void Pif::set_buttons(int port, std::uint16_t buttons, std::int8_t x, std::int8_t y) {
    if (port < 0 || port > 3) return;
    buttons_[static_cast<std::size_t>(port)] = buttons;
    stick_[static_cast<std::size_t>(port) * 2] = x;
    stick_[static_cast<std::size_t>(port) * 2 + 1] = y;
}

void Pif::run_commands() {
    int channel = 0;
    std::size_t i = 0;
    while (i < 63 && channel < 5) {
        const std::uint8_t tx = ram_[i];
        if (tx == 0xFE) break;
        if (tx == 0xFF) {  // padding
            ++i;
            continue;
        }
        if (tx == 0x00) {  // skip channel
            ++channel;
            ++i;
            continue;
        }
        if (i + 1 >= 63) break;
        const std::size_t tx_len = tx & 0x3F;
        std::uint8_t& rx_byte = ram_[i + 1];
        const std::size_t rx_len = rx_byte & 0x3F;
        const std::size_t data = i + 2;
        const std::size_t resp = data + tx_len;
        if (resp + rx_len > 63) break;
        const std::uint8_t cmd = tx_len > 0 ? ram_[data] : 0xFF;

        if (channel == kEepromChannel) {
            run_eeprom(cmd, data, tx_len, resp, rx_len, rx_byte);
        } else if (channel >= kConnectedPorts) {
            rx_byte |= 0x80;  // no device
        } else if ((cmd == 0x00 || cmd == 0xFF) && rx_len >= 3) {  // status
            ram_[resp] = 0x05;      // standard controller
            ram_[resp + 1] = 0x00;
            ram_[resp + 2] = 0x01;  // a pak is in
        } else if (cmd == 0x01 && rx_len >= 4) {  // read buttons
            const auto p = static_cast<std::size_t>(channel);
            ram_[resp] = static_cast<std::uint8_t>(buttons_[p] >> 8);
            ram_[resp + 1] = static_cast<std::uint8_t>(buttons_[p]);
            ram_[resp + 2] = static_cast<std::uint8_t>(stick_[p * 2]);
            ram_[resp + 3] = static_cast<std::uint8_t>(stick_[p * 2 + 1]);
        } else if ((cmd == 0x02 && tx_len >= 3 && rx_len >= kPakBlock + 1) ||
                   (cmd == 0x03 && tx_len >= 3 + kPakBlock && rx_len >= 1)) {
            run_pak(cmd, data, resp);
        } else {
            rx_byte |= 0x80;  // unknown command
        }
        i = resp + rx_len;
        ++channel;
    }
}

void Pif::run_eeprom(std::uint8_t cmd, std::size_t data, std::size_t tx_len, std::size_t resp, std::size_t rx_len,
                     std::uint8_t& rx_byte) {
    const std::size_t kBlocks = eeprom_bytes_ / 8;
    if ((cmd == 0x00 || cmd == 0xFF) && rx_len >= 3) {  // status: the size, idle
        ram_[resp] = 0x00, ram_[resp + 1] = eeprom_bytes_ == kLargeEeprom ? 0xC0 : 0x80, ram_[resp + 2] = 0x00;
    } else if (cmd == 0x04 && tx_len >= 2 && rx_len >= 8) {  // read a block
        const std::size_t block = (ram_[data + 1] % kBlocks) * 8;
        for (std::size_t k = 0; k < 8; ++k) ram_[resp + k] = eeprom_[block + k];
    } else if (cmd == 0x05 && tx_len >= 10 && rx_len >= 1) {  // write a block
        const std::size_t block = (ram_[data + 1] % kBlocks) * 8;
        for (std::size_t k = 0; k < 8; ++k) eeprom_[block + k] = ram_[data + 2 + k];
        eeprom_dirty_ = true;
        ram_[resp] = 0x00;  // not busy
    } else {
        rx_byte |= 0x80;
    }
}

// The address's low 5 bits are its checksum. Above 0x7FFF there is no memory: games write a
// probe at 0x8000, which a Rumble Pak would answer with 0x80 and this pak with 0.
void Pif::run_pak(std::uint8_t cmd, std::size_t data, std::size_t resp) {
    const auto address = static_cast<std::size_t>(((ram_[data + 1] << 8) | ram_[data + 2]) & 0xFFE0);
    const bool memory = address < kPakBytes && !rumble_pak_;
    if (cmd == 0x02) {
        const std::uint8_t nothing = rumble_pak_ && rumble_ready_ && address >= 0x8000 ? 0x80 : 0x00;
        for (std::size_t k = 0; k < kPakBlock; ++k) ram_[resp + k] = memory ? pak_[address + k] : nothing;
        ram_[resp + kPakBlock] = pak_crc(std::span(ram_).subspan(resp, kPakBlock));
        return;
    }
    const auto block = std::span(ram_).subspan(data + 3, kPakBlock);
    if (memory) {
        std::copy(block.begin(), block.end(), pak_.begin() + static_cast<std::ptrdiff_t>(address));
        pak_dirty_ = true;
    }
    if (rumble_pak_ && address >= 0xC000) motor_ = (block.back() & 1) != 0;
    else if (rumble_pak_ && address >= 0x8000) rumble_ready_ = block.back() == 0x80;
    ram_[resp] = pak_crc(block);
}

// The note table (pages 3 and 4): sixteen entries of 32 bytes that start with the game's code.
bool Pif::pak_has_notes() const {
    for (std::size_t note = 0x300; note < 0x500; note += 32) {
        if (std::any_of(pak_.begin() + static_cast<std::ptrdiff_t>(note), pak_.begin() + static_cast<std::ptrdiff_t>(note) + 4,
                        [](std::uint8_t b) { return b != 0; })) return true;
    }
    return false;
}

// An empty pak as libultra leaves it (osPfsInitPak): page 0 holds the ID block four times,
// pages 1 and 2 the page table (123 free pages) and its copy, pages 3 and 4 an empty directory.
std::array<std::uint8_t, Pif::kPakBytes> Pif::formatted_pak() {
    std::array<std::uint8_t, kPakBytes> pak{};
    std::array<std::uint8_t, 32> id{};
    std::fill_n(id.begin(), 4, std::uint8_t{0xFF});  // serial number: any
    id[4] = 0x05, id[5] = 0x1A, id[6] = 0x5F, id[7] = 0x13;
    id[0x19] = 0x01;  // device
    id[0x1A] = 0x01;  // banks
    unsigned sum = 0;
    for (std::size_t i = 0; i < 0x1C; i += 2) sum += static_cast<unsigned>((id[i] << 8) | id[i + 1]);
    const unsigned inverse = 0xFFF2 - (sum & 0xFFFF);
    id[0x1C] = static_cast<std::uint8_t>(sum >> 8), id[0x1D] = static_cast<std::uint8_t>(sum);
    id[0x1E] = static_cast<std::uint8_t>(inverse >> 8), id[0x1F] = static_cast<std::uint8_t>(inverse);
    for (const std::size_t at : {0x20, 0x60, 0x80, 0xC0}) std::copy(id.begin(), id.end(), pak.begin() + static_cast<std::ptrdiff_t>(at));
    for (const std::size_t page : {0x100, 0x200}) {
        unsigned check = 0;
        for (std::size_t i = 5; i < 128; ++i) {
            pak[page + i * 2 + 1] = 0x03;  // free
            check += 0x03;
        }
        pak[page + 1] = static_cast<std::uint8_t>(check);
    }
    return pak;
}

bool Pif::load_pak(std::span<const std::uint8_t> data) {
    if (data.size() != pak_.size()) return false;
    std::copy(data.begin(), data.end(), pak_.begin());
    pak_dirty_ = false;
    return true;
}

// The CIC 6105 answers 30 nibbles (PIF RAM 0x30-0x3E) with 30 of its own; a few games check
// it (n64brew "CIC-NUS", 6105 challenge). Every answer picks the table for the next one.
void Pif::answer_cic_challenge() {
    static constexpr std::array<std::uint8_t, 16> kTable0 = {4, 7, 10, 7, 14, 5, 14, 1, 12, 15, 8, 15, 6, 3, 6, 9};
    static constexpr std::array<std::uint8_t, 16> kTable1 = {4, 1, 10, 7, 14, 5, 14, 1, 12, 9, 8, 5, 6, 3, 12, 9};
    unsigned key = 0xB;
    bool second = false;
    const auto answer = [&](unsigned challenge) {
        const unsigned r = (key + 5 * challenge) & 0xF;
        key = (second ? kTable1 : kTable0)[r];
        const bool sign = (r & 8) != 0;
        const unsigned magnitude = (sign ? ~r : r) & 7;
        bool next = magnitude % 3 == 1 ? sign : !sign;
        if (second && (r == 0x1 || r == 0x9)) next = true;
        if (second && (r == 0xB || r == 0xE)) next = false;
        second = next;
        return r;
    };
    ram_[0x2E] = ram_[0x2F] = 0;
    for (std::size_t i = 0x30; i < 0x3F; ++i) {
        const unsigned high = answer(ram_[i] >> 4), low = answer(ram_[i] & 0xF);
        ram_[i] = static_cast<std::uint8_t>((high << 4) | low);
    }
}

bool Pif::load_eeprom(std::span<const std::uint8_t> data) {
    if (data.size() != eeprom_bytes_) return false;
    std::copy(data.begin(), data.end(), eeprom_.begin());
    eeprom_dirty_ = false;
    return true;
}

void Pif::after_write() {
    std::uint8_t& control = ram_[63];
    joybus_armed_ = (control & 0x01) != 0;
    if (control & 0x01) {
        run_commands();
        control &= static_cast<std::uint8_t>(~0x01);
    }
    if (control & 0x08) control &= static_cast<std::uint8_t>(~0x08);  // boot done: acknowledged
    if (control & 0x02) {
        answer_cic_challenge();
        control &= static_cast<std::uint8_t>(~0x02);
    }
}

}  // namespace ezy::n64
