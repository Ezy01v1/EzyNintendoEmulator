#include "n64/cart_save.hpp"

#include <algorithm>

#include "n64/cartridge.hpp"

namespace ezy::n64 {

namespace {

// Three letters each, separated by spaces.
constexpr std::string_view kEeprom16k =
    "NB7 NGT NFU NCW NCZ ND6 NDO ND2 N3D NMX NGC NIM NNB NMV NM8 NEV NPP NUB NPD NRZ NR7 NEP NYS";
constexpr std::string_view kSram =
    "NTE NVB NB5 CFZ NFZ NSI NG6 NGP NYW NHY NIB NPS NPA NP4 NJ5 NP6 NPE NJG CZL NZL NKG NMF NRI NUT NUM NOB CPS "
    "NPM NRE NAL NS4 NA2 NVP NWL NW2 NWX";
constexpr std::string_view kFlash =
    "NCC NCV NDA NAF NJF NKJ NZS NM6 NCK NMQ NPN NPF NPO CP2 NP3 NRH NSQ NT9 NW4 NDP";
constexpr std::string_view kEeprom4k =
    "NTW NHF NOS NTC NER NAG NAB NS3 NTN NBN NBK NFH NMU NBC NBH NHA NBM NBV NBD NCT NCH NCG NP2 NXO NCU NCX NDY "
    "NDQ NDR NN6 NDU NJM NFW NF2 NKA NFG NGL NGV NGE NHP NPG NIJ NIC NFY NKI NLL NLR NKT CLB NLB NMW NML NTM NMI "
    "NMG NMO NMS NMR NCR NEA NPW NPY NPT NRA NWQ NSU NSN NK2 NSV NFX NS6 NNA NRS NSW NSC NSA NB6 NSS NTX NT6 NTP "
    "NTJ NRC NTR NTB NGU NIR NVL NVY NJK NWC NAD NWU NYK NMZ NSM NWR";

constexpr std::uint8_t kErased = 0xFF;
constexpr std::uint32_t kFlashCommand = 0x10000;  // offset of the command register
constexpr std::size_t kPageBytes = 128, kSectorPages = 128, kPages = 1024;
constexpr std::uint8_t kProgramOk = 0x04, kEraseOk = 0x08;
// Silicon ID: device 0x11118001, maker 0x00C2001E (Macronix MX29L1100). libultra addresses
// this chip in 16-bit units, so its read DMAs come at half the byte offset.
constexpr std::array<std::uint8_t, 8> kSiliconId = {0x11, 0x11, 0x80, 0x01, 0x00, 0xC2, 0x00, 0x1E};

}  // namespace

SaveType detect_save_type(const Cartridge& cart) {
    const auto rom = cart.rom();
    const std::string id(reinterpret_cast<const char*>(&rom[0x3B]), 3);
    const char region = static_cast<char>(rom[0x3E]);
    const std::uint8_t revision = rom[0x3F];
    const auto listed = [&](std::string_view list) {
        for (std::size_t at = 0; at + 3 <= list.size(); at += 4) {
            if (list.substr(at, 3) == id) return true;
        }
        return false;
    };
    if (id.substr(1) == "ED") {  // homebrew: the revision byte says it
        switch (revision >> 4) {
            case 1: return SaveType::Eeprom4k;
            case 2: return SaveType::Eeprom16k;
            case 3: return SaveType::Sram;
            case 5: return SaveType::Flash;
            default: return SaveType::Unknown;
        }
    }
    if (id == "NK4") return region == 'J' && revision < 2 ? SaveType::Sram : SaveType::Eeprom16k;  // Kirby 64
    if ((id == "ND3" || id == "ND4") && region == 'J') return SaveType::Eeprom16k;  // Castlevania
    if (listed(kEeprom16k)) return SaveType::Eeprom16k;
    if (listed(kSram)) return SaveType::Sram;
    if (listed(kFlash)) return SaveType::Flash;
    if (listed(kEeprom4k)) return SaveType::Eeprom4k;
    return SaveType::Unknown;
}

bool wants_controller_pak(const Cartridge& cart) {
    const std::string id(reinterpret_cast<const char*>(&cart.rom()[0x3B]), 3);
    // Mario Kart 64 (its ghosts) and Wave Race 64 came out before the Rumble Pak.
    return detect_save_type(cart) == SaveType::Unknown || id == "NKT" || id == "NWR";
}

std::string_view save_type_name(SaveType type) {
    switch (type) {
        case SaveType::Unknown: return "unknown";
        case SaveType::Eeprom4k: return "EEPROM 4 Kbit";
        case SaveType::Eeprom16k: return "EEPROM 16 Kbit";
        case SaveType::Sram: return "SRAM 256 Kbit";
        case SaveType::Flash: return "FlashRAM 1 Mbit";
    }
    return "?";
}

CartSave::CartSave(SaveType type) : type_(type) { set_type(type); }

void CartSave::set_type(SaveType type) {
    type_ = type;
    data_.assign(type == SaveType::Sram ? kSramBytes : type == SaveType::Flash ? kFlashBytes : 0, kErased);
}

std::uint32_t CartSave::read32(std::uint32_t cart_address) const {
    const std::uint32_t offset = (cart_address - kBase) & ~3U;
    if (type_ == SaveType::Sram && offset < data_.size()) {
        return (static_cast<std::uint32_t>(data_[offset]) << 24) | (data_[offset + 1] << 16) | (data_[offset + 2] << 8) |
               data_[offset + 3];
    }
    if (type_ == SaveType::Flash && offset < kFlashCommand) {
        const std::size_t i = offset & 4;
        if (mode_ == Mode::ReadId) {
            return (static_cast<std::uint32_t>(kSiliconId[i]) << 24) | (kSiliconId[i + 1] << 16) |
                   (kSiliconId[i + 2] << 8) | kSiliconId[i + 3];
        }
        return i == 0 ? 0x11118000U | status_ : 0x00C2001EU;
    }
    return 0;
}

void CartSave::write32(std::uint32_t cart_address, std::uint32_t value) {
    const std::uint32_t offset = (cart_address - kBase) & ~3U;
    if (type_ == SaveType::Unknown && offset == kFlashCommand) set_type(SaveType::Flash);
    if (type_ == SaveType::Flash) {
        if (offset == kFlashCommand) command(value);
        else if (offset == 0 && mode_ == Mode::Status) status_ = 0;  // osFlashClearStatus
    } else if (type_ == SaveType::Sram && offset < data_.size()) {
        for (std::uint32_t i = 0; i < 4; ++i) data_[offset + i] = static_cast<std::uint8_t>(value >> (24 - 8 * i));
        dirty_ = true;
    }
}

void CartSave::command(std::uint32_t value) {
    const std::size_t page = (value & 0xFFFF) % kPages;
    switch (value >> 24) {
        case 0x3C: mode_ = Mode::Erase, erase_chip_ = true; break;
        case 0x4B:
            mode_ = Mode::Erase, erase_chip_ = false;
            erase_page_ = static_cast<std::uint16_t>(page);
            break;
        case 0x78:  // run the erase chosen before
            if (mode_ != Mode::Erase) break;
            if (erase_chip_) {
                std::fill(data_.begin(), data_.end(), kErased);
            } else {
                const std::size_t first = erase_page_ / kSectorPages * kSectorPages * kPageBytes;
                std::fill_n(data_.begin() + static_cast<std::ptrdiff_t>(first), kSectorPages * kPageBytes, kErased);
            }
            dirty_ = true;
            status_ = static_cast<std::uint8_t>(status_ | kEraseOk);
            mode_ = Mode::Status;
            break;
        case 0xB4: mode_ = Mode::PageBuffer; break;
        case 0xA5:  // program the page from the buffer
            for (std::size_t i = 0; i < kPageBytes; ++i) data_[page * kPageBytes + i] &= page_[i];
            dirty_ = true;
            status_ = static_cast<std::uint8_t>(status_ | kProgramOk);
            mode_ = Mode::Status;
            break;
        case 0xD2: mode_ = Mode::Status; break;
        case 0xE1: mode_ = Mode::ReadId; break;
        case 0xF0: mode_ = Mode::ReadArray; break;
        default: break;
    }
}

std::uint8_t CartSave::dma_read(std::uint32_t cart_address, std::uint32_t offset) const {
    const std::uint32_t start = cart_address - kBase;
    if (type_ == SaveType::Sram) {
        const std::uint32_t at = start + offset;
        return at < data_.size() ? data_[at] : 0;
    }
    if (type_ == SaveType::Flash) {
        if (mode_ == Mode::ReadId) return kSiliconId[offset & 7];
        if (mode_ != Mode::ReadArray) return static_cast<std::uint8_t>(read32(kBase + (offset & 4)) >> (24 - 8 * (offset & 3)));
        const std::uint32_t at = (start & 0xFFFF) * 2 + offset;
        return at < data_.size() ? data_[at] : 0;
    }
    return 0;
}

void CartSave::dma_write(std::uint32_t cart_address, std::span<const std::uint8_t> bytes) {
    const std::uint32_t start = cart_address - kBase;
    if (type_ == SaveType::Unknown && start < kSramBytes) set_type(SaveType::Sram);
    if (type_ == SaveType::Sram) {
        if (start >= data_.size()) return;
        const std::size_t count = std::min<std::size_t>(bytes.size(), data_.size() - start);
        std::copy_n(bytes.begin(), count, data_.begin() + start);
        dirty_ = true;
    } else if (type_ == SaveType::Flash && mode_ == Mode::PageBuffer) {
        std::copy_n(bytes.begin(), std::min(bytes.size(), page_.size()), page_.begin());
    }
}

bool CartSave::load(std::span<const std::uint8_t> data) {
    if (type_ == SaveType::Unknown) {
        if (data.size() == kSramBytes) set_type(SaveType::Sram);
        else if (data.size() == kFlashBytes) set_type(SaveType::Flash);
    }
    if (data_.empty() || data.size() != data_.size()) return false;
    std::copy(data.begin(), data.end(), data_.begin());
    dirty_ = false;
    return true;
}

}  // namespace ezy::n64
