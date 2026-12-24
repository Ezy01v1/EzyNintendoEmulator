#include "n64/pi.hpp"

#include <algorithm>
#include <vector>

namespace ezy::n64 {

namespace {

constexpr std::uint32_t kStatusDmaBusy = 1, kStatusIoBusy = 2, kStatusError = 4, kStatusInterrupt = 8;

// Domain 1 address 2 is the cartridge ROM; domain 2 (0x05000000-0x0FFFFFFF) is SRAM,
// FlashRAM (CartSave) and the 64DD, which is not emulated (reads as 0).
constexpr std::uint32_t kRomBase = 0x10000000;

bool is_domain2(std::uint32_t cart) { return cart >= 0x05000000 && cart < 0x10000000 && !(cart >= 0x06000000 && cart < 0x08000000); }

}  // namespace

std::uint32_t Pi::read(std::uint32_t offset) const {
    switch (offset & 0x3F) {
        case 0x00: return dram_addr_;
        case 0x04: return cart_addr_;
        case 0x08: return rd_len_;
        case 0x0C: return wr_len_;
        case 0x10:
            return (busy_ ? kStatusDmaBusy : 0) | (error_ ? kStatusError : 0) | (interrupt_ ? kStatusInterrupt : 0);
        default: {
            const std::uint32_t i = ((offset & 0x3F) - 0x14) / 4;
            return i < domain_.size() ? domain_[i] : 0;
        }
    }
}

std::uint64_t Pi::dma_cycles(std::uint32_t cart_addr, std::uint32_t length) const {
    const std::size_t d = is_domain2(cart_addr) ? 4 : 0;
    const std::uint64_t lat = domain_[d] & 0xFF, pwd = domain_[d + 1] & 0xFF, pgs = domain_[d + 2] & 0xF,
                        rls = domain_[d + 3] & 0x3;
    const std::uint64_t page = std::uint64_t{1} << (pgs + 2);
    const std::uint64_t pages = (length + page - 1) / page;
    const std::uint64_t halfwords = (length + 1) / 2;
    // Each page pays the latency and 14 cycles to send its address, each 16-bit transfer the
    // pulse width and release, and each 128 bytes 28 cycles to go from the PI's buffer to
    // RDRAM. These are RCP cycles (62.5 MHz); the CPU runs at 1.5 times that.
    const std::uint64_t rcp_cycles = pages * (14 + lat + 1) + halfwords * (pwd + 1 + rls + 1) + length / 128 * 28;
    return rcp_cycles * 3 / 2;
}

void Pi::write(std::uint32_t offset, std::uint32_t value, Mi& mi, Scheduler& scheduler, std::span<std::uint8_t> rdram,
               const Cartridge& cart, CartSave& save) {
    switch (offset & 0x3F) {
        case 0x00: dram_addr_ = value & 0x00FFFFFE; return;
        case 0x04: cart_addr_ = value & 0xFFFFFFFE; return;
        case 0x10:
            if (value & 1) {  // reset the controller: stops a DMA, clears the error
                busy_ = false;
                error_ = false;
                scheduler.cancel(EventType::PiDma);
            }
            if (value & 2) {
                interrupt_ = false;
                mi.clear(MiInterrupt::Pi);
            }
            return;
        case 0x08:    // PI_RD_LEN: RDRAM -> cartridge (only SRAM/FlashRAM take it)
        case 0x0C: {  // PI_WR_LEN: cartridge -> RDRAM
            const bool to_rdram = (offset & 0x3F) == 0x0C;
            const std::uint32_t length = (value & 0x00FFFFFF) + 1;
            const std::uint32_t cart_start = cart_addr_;
            if (to_rdram) {
                copy_to_rdram(length, rdram, cart, save);
            } else {
                copy_from_rdram(length, rdram, save);
                // Whoever takes the data, the addresses move on.
                dram_addr_ = (dram_addr_ + length + 7) & 0x00FFFFF8;
                cart_addr_ = (cart_addr_ + length + 1) & 0xFFFFFFFE;
            }
            // Both length registers read 0x7F once a DMA has run.
            rd_len_ = 0x7F;
            wr_len_ = 0x7F;
            busy_ = true;
            scheduler.schedule_in(EventType::PiDma, dma_cycles(cart_start, length));
            return;
        }
        default: {
            const std::uint32_t i = ((offset & 0x3F) - 0x14) / 4;
            if (i < domain_.size()) domain_[i] = value & 0xFF;
            return;
        }
    }
}

// Cartridge -> RDRAM, the way the PI really moves data (PeterLemon DMAAlignment-PI-cart,
// n64brew "Peripheral Interface", DMA): through a 128-byte buffer, one block at a time.
// The cartridge side is read in 16-bit units. Each block ends RDRAM-side on an 8-byte
// boundary; the first block, when PI_DRAM_ADDR isn't 8-aligned, loses as many bytes as
// the misalignment (from its even-rounded length).
void Pi::copy_to_rdram(std::uint32_t length, std::span<std::uint8_t> rdram, const Cartridge& cart, const CartSave& save) {
    const std::uint32_t cart_start = cart_addr_;
    std::array<std::uint8_t, 128> block{};
    bool first = true;
    std::int64_t remaining = length;
    while (remaining > 0) {
        const std::uint32_t misalign = dram_addr_ & 7;
        const auto block_len = static_cast<std::int64_t>(128 - misalign);
        std::int64_t cur = remaining < block_len ? remaining : block_len;
        remaining -= cur;
        if (remaining & 1) remaining += 1;
        const std::int64_t cart_len = (cur + 1) & ~std::int64_t{1};
        for (std::int64_t i = 0; i < cart_len; ++i) {
            const std::uint32_t c = cart_addr_ + static_cast<std::uint32_t>(i);
            std::uint8_t& byte = block[static_cast<std::size_t>(i)];
            if (CartSave::contains(cart_start)) byte = save.dma_read(cart_start, c - cart_start);
            else byte = c >= kRomBase && c - kRomBase < cart.rom().size() ? cart.rom()[c - kRomBase] : 0;
        }
        cart_addr_ += static_cast<std::uint32_t>(cart_len);
        if (first) {
            if (cur == block_len - 1) ++cur;
            cur = cur - misalign > 0 ? cur - misalign : 0;
        }
        for (std::int64_t i = 0; i < cur; ++i) {
            if (dram_addr_ < rdram.size()) rdram[dram_addr_] = block[static_cast<std::size_t>(i)];
            ++dram_addr_;
        }
        dram_addr_ = (dram_addr_ + 7) & 0x00FFFFF8;
        first = false;
    }
}

void Pi::copy_from_rdram(std::uint32_t length, std::span<const std::uint8_t> rdram, CartSave& save) {
    if (!CartSave::contains(cart_addr_)) return;
    std::vector<std::uint8_t> bytes(std::min<std::size_t>(length, CartSave::kFlashBytes));
    for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = dram_addr_ + i < rdram.size() ? rdram[dram_addr_ + i] : 0;
    save.dma_write(cart_addr_, bytes);
}

void Pi::finish_dma(Mi& mi) {
    busy_ = false;
    interrupt_ = true;
    mi.raise(MiInterrupt::Pi);
}

}  // namespace ezy::n64
