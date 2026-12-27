#include "gc/wii/wii_boot.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

#include "gc/disc.hpp"
#include "gc/gekko/gekko.hpp"
#include "gc/gekko/gekko_ops.hpp"
#include "gc/memory.hpp"
#include "gc/wii/nand.hpp"

namespace ezy::gc::wii {

namespace {

constexpr std::uint32_t kRfi = 0x4C000064, kReturn = 0x4E800020;

std::uint32_t be32(std::span<const std::uint8_t> bytes, std::size_t at) {
    return std::uint32_t{bytes[at]} << 24 | std::uint32_t{bytes[at + 1]} << 16 | std::uint32_t{bytes[at + 2]} << 8 | bytes[at + 3];
}

void set_up_memory(Memory& memory, Disc& disc, const HleBootOptions& options) {
    const auto put = [&](std::uint32_t at, std::uint32_t value) { memory.write32(at, value); };
    std::ranges::copy(disc.header().first(0x20), memory.mem1().begin());
    put(0x20, 0x0D15EA5E);
    put(0x24, 1);
    put(0x28, Memory::kMem1Size);
    put(0x2C, 0x00000023);  // a retail Wii
    put(0x34, 0x817FEC60);
    put(0xCC, 0);           // NTSC
    put(0xF0, Memory::kMem1Size);
    put(0xF8, 243'000'000);
    put(0xFC, 729'000'000);
    memory.write64(0x30D8, options.seconds_since_2000 * 60'750'000ull);
    put(0x30E4, 0x00008201);
    // What IOS leaves. Its version is the one the game's title metadata asks for.
    const std::uint32_t ios = be32(disc.tmd(), 0x188) & 0xFF;
    const std::uint32_t revision = ios == 36 ? 0x0E18 : ios == 53 ? 0x161F : ios == 56 ? 0x161E : 0x1C0F;
    const std::uint32_t end = ios >= 28 && ios != 30 && ios != 31 && ios != 33 && ios != 34 && ios != 35 && ios < 36 ? 0x93800000 : ios < 28 ? 0x93400000 : 0x93600000;
    put(0x3100, Memory::kMem1Size);
    put(0x3104, Memory::kMem1Size);
    put(0x3108, 0x81800000);
    put(0x310C, 0);
    put(0x3110, 0x81800000);
    put(0x3114, 0xDEADBEEF);
    put(0x3118, kMem2Size);
    put(0x311C, kMem2Size);
    put(0x3120, end);
    put(0x3124, 0x90000800);
    put(0x3128, end - 0x20000);
    put(0x312C, 0xDEADBEEF);
    put(0x3130, end - 0x20000);
    put(0x3134, end);
    put(0x3138, 0x11);
    put(0x313C, 0xDEADBEEF);
    put(0x3140, ios << 16 | revision);
    put(0x3144, 0x00030110);
    put(0x3148, end);
    put(0x314C, end + 0x20000);
    put(0x3150, 0xDEADBEEF);
    put(0x3154, 0xDEADBEEF);
    put(0x3158, 0x0000FF16);
    put(0x315C, 0x80AD0113);
    put(0x3160, 0);
    std::ranges::copy(disc.header().first(4), memory.mem1().begin() + 0x3180);
    put(0x3184, 0x80000000);
    put(0x3188, ios << 16 | revision);
    put(0x3194, 0);
    put(0x3198, static_cast<std::uint32_t>(disc.partition() >> 2));
    std::ranges::copy(console_settings(), memory.mem1().begin() + 0x3800);
    for (const std::uint32_t vector : {0x300u, 0x800u, 0xC00u}) put(vector, kRfi);
}

void set_up_processor(Gekko& cpu) {
    cpu.set_msr(Gekko::kMsrFp | Gekko::kMsrIr | Gekko::kMsrDr | Gekko::kMsrRi);
    cpu.set_spr(spr::kHid0, 0x0011C664);
    cpu.set_spr(spr::kHid2, 0xE0000000);
    cpu.set_spr(spr::kHid4, 0x83900000);
    cpu.set_spr(spr::kIbat0u, 0x80001FFF);
    cpu.set_spr(spr::kIbat0l, 0x00000002);
    cpu.set_spr(spr::kDbat0u, 0x80001FFF);
    cpu.set_spr(spr::kDbat0l, 0x00000002);
    cpu.set_spr(spr::kDbat1u, 0xC0001FFF);
    cpu.set_spr(spr::kDbat1l, 0x0000002A);
    cpu.set_spr(spr::kIbat4u, 0x90001FFF);
    cpu.set_spr(spr::kIbat4u + 1, 0x10000002);
    cpu.set_spr(spr::kDbat4u, 0x90001FFF);
    cpu.set_spr(spr::kDbat4u + 1, 0x10000002);
    cpu.set_spr(spr::kDbat4u + 2, 0xD0001FFF);
    cpu.set_spr(spr::kDbat4u + 3, 0x1000002A);
    cpu.set_gpr(1, 0x816FFFF0);
}

// The entry of the game, once its apploader has told what to load.
std::uint32_t run_apploader(Gekko& cpu, Memory& memory, Disc& disc) {
    constexpr std::uint32_t kHeader = 0x2440, kCode = 0x81200000, kHere = 0x81300000;
    std::vector<std::uint8_t> header(0x20);
    if (!disc.read(kHeader, header)) throw std::runtime_error("wii_boot: cannot read the apploader");
    const std::uint32_t size = be32(header, 0x14) + be32(header, 0x18);
    if (size > 0x100000 || !disc.read(kHeader + 0x20, memory.mem1().subspan(kCode & 0x01FFFFFF, size)))
        throw std::runtime_error("wii_boot: bad apploader");
    // Where its calls come back to, which is also a function that does nothing: what it prints with.
    memory.write32(kHere & 0x01FFFFFF, kReturn);
    const auto call = [&](std::uint32_t function, std::uint32_t a, std::uint32_t b, std::uint32_t c) {
        constexpr std::uint64_t kMost = 100'000'000;
        const auto stack = cpu.gpr(1);
        cpu.set_gpr(3, a);
        cpu.set_gpr(4, b);
        cpu.set_gpr(5, c);
        cpu.set_lr(kHere + 0x40);
        cpu.set_pc(function);
        for (std::uint64_t n = 0; cpu.pc() != kHere + 0x40; ++n) {
            if (n == kMost) throw std::runtime_error("wii_boot: the apploader does not end");
            (void)cpu.step();
        }
        cpu.set_gpr(1, stack);
        return cpu.gpr(3);
    };
    const auto argument = [&](std::uint32_t n) { return memory.read32((kHere & 0x01FFFFFF) + 4 * n); };
    call(be32(header, 0x10), kHere + 4, kHere + 8, kHere + 12);
    const auto init = argument(1), next = argument(2), close = argument(3);
    call(init, kHere, 0, 0);
    while (call(next, kHere + 4, kHere + 8, kHere + 12)) {
        const auto to = argument(1) & 0x3FFFFFFF, bytes = argument(2);
        if (!is_ram(to, bytes, memory.mem1().size()) || !disc.read(std::uint64_t{argument(3)} << 2, memory.mem1().subspan(to, bytes)))
            throw std::runtime_error("wii_boot: the apploader asks for what is not there");
    }
    return call(close, 0, 0, 0);
}

}  // namespace

void wii_boot(Gekko& cpu, Memory& memory, Disc& disc, const HleBootOptions& options) {
    cpu.set_broadway(true);
    set_up_memory(memory, disc, options);
    set_up_processor(cpu);
    const auto entry = run_apploader(cpu, memory, disc);
    set_up_processor(cpu);
    cpu.set_pc(entry);
}

}  // namespace ezy::gc::wii
