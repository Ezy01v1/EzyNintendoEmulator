#pragma once

#include <cstdint>

#include "gc/mem1_writes.hpp"
#include "jit/context.hpp"

namespace ezy::gc {

// What the Gekko sees of the GameCube: physical, big-endian memory accesses (values are in
// host order). BAT translation happens in the CPU, so tests can use a flat array. The CPU
// passes word, halfword and doubleword accesses at their natural alignment only; it splits
// unaligned ones into bytes. An address with nothing behind it is the bus's to report
// (by throwing GekkoError).
class CpuBus {
public:
    virtual ~CpuBus() = default;

    void set_mem1_writes(Mem1Writes writes) { writes_ = writes; }
    const Mem1Writes& mem1_writes() const { return writes_; }
    // Where the write-gather pipe collects its bytes, for code that never completes a burst
    // there itself. nullptr if there is no pipe.
    virtual jit::GatherBuffer* gather_buffer() noexcept { return nullptr; }
    // A store there, if there is one.
    virtual void store_gathered(std::uint64_t /*value*/, unsigned /*bytes*/) {}

    virtual std::uint8_t read8(std::uint32_t paddr) = 0;
    virtual std::uint16_t read16(std::uint32_t paddr) = 0;
    virtual std::uint32_t read32(std::uint32_t paddr) = 0;
    virtual std::uint64_t read64(std::uint32_t paddr) = 0;
    virtual void write8(std::uint32_t paddr, std::uint8_t value) = 0;
    virtual void write16(std::uint32_t paddr, std::uint16_t value) = 0;
    virtual void write32(std::uint32_t paddr, std::uint32_t value) = 0;
    virtual void write64(std::uint32_t paddr, std::uint64_t value) = 0;

    // HID2[LCE] changed: the 16 KiB locked cache at physical 0xE0000000 exists only while it is
    // set (750CL manual; design, "Memoria y bus"). The Gekko calls this on every HID2 write
    // and on reset. A bus without a locked cache ignores it.
    virtual void set_locked_cache_enabled(bool /*enabled*/) {}
    // Its bytes while it exists, for code that translates the address itself; otherwise nullptr.
    virtual std::uint8_t* locked_cache() noexcept { return nullptr; }

private:
    Mem1Writes writes_;
};

}  // namespace ezy::gc
