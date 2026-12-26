#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "disc_builder.hpp"
#include "gc/gamecube.hpp"
#include "gc/gx/deferred_copies.hpp"
#include "gc/gekko/gekko.hpp"
#include "gc/gx_fifo.hpp"
#include "gc/gx/backend.hpp"
#include "gc/gx/draw_queue.hpp"
#include "gc/gx/transform.hpp"
#include "gc/gx/vertex_loader.hpp"
#include "gc/gx_vertex.hpp"
#include "gc/memory.hpp"
#include "gc/pi.hpp"
#include "gc/vi.hpp"

using namespace ezy::gc;

namespace {
// CP registers (Dolphin's CommandProcessor.h), 16 bits each; the FIFO ones are LO/HI pairs.
constexpr std::uint32_t kCpStatus = 0x00, kCpCtrl = 0x02, kCpClear = 0x04, kCpBase = 0x20, kCpEnd = 0x24,
                        kCpHiMark = 0x28, kCpLoMark = 0x2C, kCpDistance = 0x30, kCpWptr = 0x34, kCpRptr = 0x38,
                        kCpBreakpoint = 0x3C;
// CTRL bits (UCPCtrlReg) and STATUS bits (UCPStatusReg).
constexpr std::uint16_t kGpRead = 0x01, kBpEnable = 0x02, kOverflowInt = 0x04, kUnderflowInt = 0x08,
                        kGpLink = 0x10, kBpInt = 0x20;
constexpr std::uint16_t kHiMark = 0x01, kLoMark = 0x02, kReadIdle = 0x04, kCommandIdle = 0x08, kAtBreakpoint = 0x10;
// PE registers (Dolphin's PixelEngine.h) and CTRL bits (UPECtrlReg).
constexpr std::uint32_t kPeCtrl = 0x0A, kPeToken = 0x0E;
constexpr std::uint16_t kTokenEnable = 0x1, kFinishEnable = 0x2, kTokenAck = 0x4, kFinishAck = 0x8;
// PI registers.
constexpr std::uint32_t kPiMask = 0x04, kPiFifoBase = 0x0C, kPiFifoEnd = 0x10, kPiFifoWptr = 0x14, kPiFifoReset = 0x18;
// The opcode no command uses (Dolphin's OpcodeDecoding.h): filler that stops a mis-sized parse.
constexpr std::uint8_t kJunk = 0x18;

// A command stream, as the SDK's GX macros write it to the pipe.
struct Cmds {
    std::vector<std::uint8_t> b;
    Cmds& u8(std::uint32_t v) {
        b.push_back(static_cast<std::uint8_t>(v));
        return *this;
    }
    Cmds& u16(std::uint32_t v) { return u8(v >> 8).u8(v); }
    Cmds& u32(std::uint32_t v) { return u16(v >> 16).u16(v); }
    Cmds& nop(int n = 1) {
        for (int i = 0; i < n; ++i) u8(0x00);
        return *this;
    }
    Cmds& junk(int n) {
        for (int i = 0; i < n; ++i) u8(kJunk);
        return *this;
    }
    Cmds& cp(std::uint8_t reg, std::uint32_t value) { return u8(0x08).u8(reg).u32(value); }
    Cmds& bp(std::uint8_t reg, std::uint32_t value) { return u8(0x61).u32(std::uint32_t{reg} << 24 | (value & 0xFFFFFF)); }
    Cmds& xf(std::uint16_t address, int count) {
        u8(0x10).u32(std::uint32_t(count - 1) << 16 | address);
        for (int i = 0; i < count; ++i) u32(0x18181818);  // junk opcodes: mis-sizing shows
        return *this;
    }
    // LOAD_XF_REG with real values.
    Cmds& xf_values(std::uint16_t address, std::initializer_list<std::uint32_t> values) {
        u8(0x10).u32(std::uint32_t(values.size() - 1) << 16 | address);
        for (const std::uint32_t v : values) u32(v);
        return *this;
    }
    Cmds& f32(float v) { return u32(std::bit_cast<std::uint32_t>(v)); }
    Cmds& call_dl(std::uint32_t address, std::uint32_t size) { return u8(0x40).u32(address).u32(size); }
    // A primitive whose vertex data is `bytes` junk bytes.
    Cmds& primitive(std::uint8_t opcode, std::uint16_t count, int bytes) { return u8(opcode).u16(count).junk(bytes); }
    // NOPs up to a multiple of 32 bytes (GXFlush pads with 32 zero bytes the same way).
    Cmds& pad() {
        while (b.size() % 32 != 0) u8(0x00);
        return *this;
    }
};

std::uint64_t count(const GxFifo& gx, GxCommand kind) { return gx.counters().commands[static_cast<std::size_t>(kind)]; }

// Pipe, PI and CP over a plain MEM1, without a CPU.
struct GxRig {
    Pi pi;
    std::vector<std::uint8_t> ram = std::vector<std::uint8_t>(Memory::kMem1Size, 0);
    GxFifo gx{pi, ram};

    void cp_write32(std::uint32_t reg, std::uint32_t value) {
        gx.cp().write16(reg, static_cast<std::uint16_t>(value));        // LO
        gx.cp().write16(reg + 2, static_cast<std::uint16_t>(value >> 16));  // HI
    }
    std::uint32_t cp_read32(std::uint32_t reg) {
        return std::uint32_t{gx.cp().read16(reg)} | std::uint32_t{gx.cp().read16(reg + 2)} << 16;
    }
    std::uint16_t status() { return gx.cp().read16(kCpStatus); }
    // One FIFO from `base` to `end` (the address of its last 32-byte block) that the CPU
    // writes and the CP reads, linked: what GXSetCPUFifo and GXSetGPFifo with one FIFO do.
    void linked_fifo(std::uint32_t base, std::uint32_t end, std::uint16_t extra_ctrl = 0) {
        pi.write32(kPiFifoBase, base);
        pi.write32(kPiFifoEnd, end);
        pi.write32(kPiFifoWptr, base);
        gx.cp().write16(kCpCtrl, 0);
        cp_write32(kCpBase, base);
        cp_write32(kCpEnd, end);
        cp_write32(kCpWptr, base);
        cp_write32(kCpRptr, base);
        cp_write32(kCpDistance, 0);
        cp_write32(kCpHiMark, end - base);
        cp_write32(kCpLoMark, 0);
        gx.cp().write16(kCpCtrl, kGpRead | kGpLink | extra_ctrl);
    }
    void send(const Cmds& cmds) { gx.write(cmds.b); }
    void put(std::uint32_t address, const Cmds& cmds) { std::copy(cmds.b.begin(), cmds.b.end(), ram.begin() + address); }
};

// The YUV bytes of an XFB row of `pixels` pixels (Y U Y V per pair).
std::vector<std::uint8_t> yuv_row(Yuv c, int pixels) {
    std::vector<std::uint8_t> row;
    for (int x = 0; x < pixels; x += 2) row.insert(row.end(), {c.y, c.u, c.y, c.v});
    return row;
}
bool row_is(const std::vector<std::uint8_t>& ram, std::uint32_t at, const std::vector<std::uint8_t>& bytes) {
    return std::equal(bytes.begin(), bytes.end(), ram.begin() + at);
}
bool all_bytes(const std::vector<std::uint8_t>& ram, std::uint32_t at, std::uint32_t n, std::uint8_t v) {
    return std::all_of(ram.begin() + at, ram.begin() + at + n, [v](std::uint8_t x) { return x == v; });
}
}  // namespace

TEST_CASE("pipe writes reach the FIFO in 32-byte bursts and wrap from end to base") {
    Memory mem;
    Pi pi;
    GxFifo gx(pi, mem.mem1());
    mem.set_write_gather_pipe(&gx);
    // A three-block FIFO; the CP is not reading (CTRL 0), so the data stays in RAM.
    pi.write32(kPiFifoBase, 0x10000);
    pi.write32(kPiFifoEnd, 0x10040);
    pi.write32(kPiFifoWptr, 0x10000);
    auto ram_at = [&](std::uint32_t a) { return mem.mem1()[a]; };

    // 31 bytes, every store size the CPU has: nothing reaches RAM yet.
    std::uint32_t k = 0;
    auto byte = [&] { return static_cast<std::uint8_t>(k++); };
    mem.write8(Memory::kPipeBase, byte());
    for (int i = 0; i < 3; ++i) {
        const std::uint16_t hi = byte();
        mem.write16(Memory::kPipeBase, static_cast<std::uint16_t>(hi << 8 | byte()));
    }
    for (int i = 0; i < 2; ++i) {
        std::uint32_t w = 0;
        for (int j = 0; j < 4; ++j) w = w << 8 | byte();
        mem.write32(Memory::kPipeBase, w);
    }
    for (int i = 0; i < 2; ++i) {
        std::uint64_t d = 0;
        for (int j = 0; j < 8; ++j) d = d << 8 | byte();
        mem.write64(Memory::kPipeBase + 0x10, d);  // any address in the pipe's page
    }
    REQUIRE(k == 31);
    CHECK(ram_at(0x10000) == 0);
    CHECK(ram_at(0x10001) == 0);
    CHECK(pi.fifo_write_pointer() == 0x10000);
    CHECK(gx.counters().fifo_bytes == 0);

    // The 32nd byte sends the burst, in order, and moves the write pointer one block on.
    mem.write8(Memory::kPipeBase, byte());
    for (std::uint32_t i = 0; i < 32; ++i) CHECK(ram_at(0x10000 + i) == i);
    CHECK(pi.fifo_write_pointer() == 0x10020);
    CHECK(gx.counters().fifo_bytes == 32);

    // Two more blocks: the second lands at the end register's address, then the pointer wraps.
    for (int i = 0; i < 16; ++i) {
        std::uint32_t w = 0;
        for (int j = 0; j < 4; ++j) w = w << 8 | byte();
        mem.write32(Memory::kPipeBase, w);
    }
    for (std::uint32_t i = 32; i < 96; ++i) CHECK(ram_at(0x10000 + i) == i);
    CHECK(pi.fifo_write_pointer() == 0x10000);
    // It says that it has wrapped until the CPU writes it: how GXEndDisplayList knows that a list
    // did not fit.
    CHECK(pi.read32(kPiFifoWptr) == (0x10000u | 1u << 26));
    for (int i = 0; i < 32; ++i) mem.write8(Memory::kPipeBase, byte());
    for (std::uint32_t i = 0; i < 32; ++i) CHECK(ram_at(0x10000 + i) == 96 + i);  // back at the base
    CHECK(ram_at(0x10060) == 0);                                                     // never past the end
    CHECK(pi.fifo_write_pointer() == 0x10020);
    CHECK(pi.read32(kPiFifoWptr) == (0x10020u | 1u << 26));
    pi.write32(kPiFifoWptr, 0x10020);
    CHECK(pi.read32(kPiFifoWptr) == 0x10020u);
    CHECK(gx.counters().fifo_bytes == 128);

    SUBCASE("linked, the CP's write pointer and distance follow each burst within the CP's FIFO") {
        gx.cp().write16(kCpBase, 0x0000);
        gx.cp().write16(kCpBase + 2, 0x0001);
        gx.cp().write16(kCpEnd, 0x0040);
        gx.cp().write16(kCpEnd + 2, 0x0001);
        gx.cp().write16(kCpWptr, 0x0020);
        gx.cp().write16(kCpWptr + 2, 0x0001);
        gx.cp().write16(kCpCtrl, kGpLink);  // linked, not reading
        for (int i = 0; i < 32; ++i) mem.write8(Memory::kPipeBase, 0);
        CHECK(gx.cp().read16(kCpWptr) == 0x0040);
        CHECK(gx.cp().read16(kCpDistance) == 32);
        for (int i = 0; i < 32; ++i) mem.write8(Memory::kPipeBase, 0);
        CHECK(gx.cp().read16(kCpWptr) == 0x0000);  // wrapped to the CP's base
        CHECK(gx.cp().read16(kCpWptr + 2) == 0x0001);
        CHECK(gx.cp().read16(kCpDistance) == 64);
        CHECK(pi.fifo_write_pointer() == 0x10000);  // the PI's own pointer wrapped as well
    }
    SUBCASE("a burst outside MEM1 stops with its address") {
        pi.write32(kPiFifoBase, 0x01800000);
        pi.write32(kPiFifoEnd, 0x01800020);
        pi.write32(kPiFifoWptr, 0x01800000);
        for (int i = 0; i < 31; ++i) mem.write8(Memory::kPipeBase, 0);
        try {
            mem.write8(Memory::kPipeBase, 0);
            FAIL("no error");
        } catch (const BusError& e) {
            CHECK(e.word_or_address == 0x01800000);
            CHECK(std::string(e.what()).find("0x01800000") != std::string::npos);
        }
        // The failed burst's 32 bytes are dropped: the next store starts a new burst (and never
        // writes past the gather buffer). With the pointer back in MEM1, it lands there.
        CHECK(gx.counters().fifo_bytes == 128);
        mem.write8(Memory::kPipeBase, 0x5A);
        pi.write32(kPiFifoWptr, 0x10000);
        for (int i = 0; i < 31; ++i) mem.write8(Memory::kPipeBase, 0x5B);
        CHECK(ram_at(0x10000) == 0x5A);
        CHECK(ram_at(0x10001) == 0x5B);
        CHECK(ram_at(0x1001F) == 0x5B);
        CHECK(pi.fifo_write_pointer() == 0x10020);
        CHECK(gx.counters().fifo_bytes == 160);
    }
}

TEST_CASE("primitive sizes from VCD/VAT") {
    constexpr std::uint32_t kDirect = 1, kIndex8 = 2, kIndex16 = 3;
    auto pos = [](std::uint32_t t) { return t << 9; };
    auto nrm = [](std::uint32_t t) { return t << 11; };
    auto col0 = [](std::uint32_t t) { return t << 13; };
    auto col1 = [](std::uint32_t t) { return t << 15; };
    auto tex = [](unsigned n, std::uint32_t t) { return t << (2 * n); };
    // VAT_A fields.
    constexpr std::uint32_t kXyz = 1, kNbt = 1u << 9, kTex0St = 1u << 21, kIndex3 = 1u << 31;
    auto pos_fmt = [](std::uint32_t f) { return f << 1; };
    auto nrm_fmt = [](std::uint32_t f) { return f << 10; };
    auto col0_fmt = [](std::uint32_t f) { return f << 14; };
    auto col1_fmt = [](std::uint32_t f) { return f << 18; };
    auto tex0_fmt = [](std::uint32_t f) { return f << 22; };
    constexpr std::uint32_t kU8 = 0, kS8 = 1, kU16 = 2, kS16 = 3, kF32 = 4;

    // The VAT group used is 3; the others hold values that would give other sizes.
    auto size = [](std::uint32_t lo, std::uint32_t hi, std::uint32_t a, std::uint32_t b = 0, std::uint32_t c = 0) {
        VertexFormat f;
        f.vcd_lo = lo;
        f.vcd_hi = hi;
        f.vat_a.fill(0xFFFFFFFF);
        f.vat_b.fill(0xFFFFFFFF);
        f.vat_c.fill(0xFFFFFFFF);
        f.vat_a[3] = a;
        f.vat_b[3] = b;
        f.vat_c[3] = c;
        return f.vertex_size(3);
    };

    CHECK(size(0, 0, 0) == 0u);
    // Position: direct, 2 or 3 components of the format's size; indexed, the index.
    CHECK(size(pos(kDirect), 0, kXyz | pos_fmt(kF32)) == 12u);
    CHECK(size(pos(kDirect), 0, pos_fmt(kS16)) == 4u);
    CHECK(size(pos(kDirect), 0, pos_fmt(kU8)) == 2u);
    CHECK(size(pos(kDirect), 0, kXyz | pos_fmt(kS8)) == 3u);
    CHECK(size(pos(kDirect), 0, kXyz | pos_fmt(5)) == 12u);  // invalid formats read as floats
    CHECK(size(pos(kIndex8), 0, kXyz | pos_fmt(kF32)) == 1u);
    CHECK(size(pos(kIndex16), 0, kXyz | pos_fmt(kF32)) == 2u);
    // Normal: N is 3 components, NBT 9; indexed NBT takes 3 indices only with NormalIndex3.
    CHECK(size(nrm(kDirect), 0, nrm_fmt(kS8)) == 3u);
    CHECK(size(nrm(kDirect), 0, kNbt | nrm_fmt(kS16)) == 18u);
    CHECK(size(nrm(kDirect), 0, kNbt | nrm_fmt(kF32) | kIndex3) == 36u);
    CHECK(size(nrm(kIndex8), 0, kNbt | kIndex3) == 3u);
    CHECK(size(nrm(kIndex16), 0, kNbt | kIndex3) == 6u);
    CHECK(size(nrm(kIndex16), 0, kNbt) == 2u);
    CHECK(size(nrm(kIndex8), 0, kIndex3) == 1u);
    // Colors: by format; indexed, the index; formats 6-7 do not exist.
    const std::uint32_t color_bytes[6] = {2, 3, 4, 2, 3, 4};
    for (std::uint32_t f = 0; f < 6; ++f) {
        CHECK(size(col0(kDirect), 0, col0_fmt(f)) == color_bytes[f]);
        CHECK(size(col1(kDirect), 0, col1_fmt(f)) == color_bytes[f]);
    }
    CHECK(size(col0(kIndex16), 0, col0_fmt(7)) == 2u);
    CHECK(size(col1(kIndex8), 0, 0) == 1u);
    CHECK_FALSE(size(col0(kDirect), 0, col0_fmt(6)).has_value());
    CHECK_FALSE(size(col1(kDirect), 0, col1_fmt(7)).has_value());
    CHECK(size(0, 0, col0_fmt(7)) == 0u);  // an absent attribute's format does not matter
    // Texture coordinates: s or st, of the format's size, each from its own VAT word.
    CHECK(size(0, tex(0, kDirect), kTex0St | tex0_fmt(kF32)) == 8u);
    CHECK(size(0, tex(0, kDirect), tex0_fmt(kU16)) == 2u);
    CHECK(size(0, tex(1, kDirect), 0, kU8 << 1) == 1u);                       // VAT_B bits 0-3
    CHECK(size(0, tex(2, kDirect), 0, 1u << 9 | kS16 << 10) == 4u);           // VAT_B bits 9-12
    CHECK(size(0, tex(3, kDirect), 0, 1u << 18 | kF32 << 19) == 8u);          // VAT_B bits 18-21
    CHECK(size(0, tex(4, kDirect), 0, 1u << 27 | kS16 << 28) == 4u);          // VAT_B bits 27-30
    CHECK(size(0, tex(5, kDirect), 0, 0, 1u << 5 | kU16 << 6) == 4u);         // VAT_C bits 5-8
    CHECK(size(0, tex(6, kDirect), 0, 0, kS8 << 15) == 1u);                   // VAT_C bits 14-17
    CHECK(size(0, tex(7, kDirect), 0, 0, 1u << 23 | kF32 << 24) == 8u);       // VAT_C bits 23-26
    CHECK(size(0, tex(6, kIndex16), 0, 0, 1u << 14 | kF32 << 15) == 2u);
    // Matrix indices: one byte each.
    CHECK(size(1u | 1u << 1 | 1u << 8, 0, 0) == 3u);
    // Everything together: position matrix + xyz f32 + N s8 + RGBA8888 + st s16 + s u8.
    CHECK(size(1u | pos(kDirect) | nrm(kDirect) | col0(kDirect), tex(0, kDirect) | tex(1, kDirect),
               kXyz | pos_fmt(kF32) | nrm_fmt(kS8) | col0_fmt(5) | kTex0St | tex0_fmt(kS16), kU8 << 1) ==
          1u + 12 + 3 + 4 + 4 + 1);

    // A triangle list of 3 vertices through the FIFO: xyz f32 + RGBA8888 + st s16 = 20 bytes
    // each, so the command is 3 + 60 bytes and the token after it is parsed where it is.
    GxRig rig;
    rig.linked_fifo(0x20000, 0x20FE0);
    Cmds cmds;
    cmds.cp(0x50, pos(kDirect) | col0(kDirect))
        .cp(0x60, tex(0, kDirect))
        .cp(0x71, kXyz | pos_fmt(kF32) | col0_fmt(5) | kTex0St | tex0_fmt(kS16))  // VAT_A, group 1
        .primitive(0x91, 3, 60)                                                     // triangles, VAT 1
        .bp(0x47, 0xBEEF)
        .pad();
    REQUIRE(cmds.b.size() == 96);  // 18 + 63 + 5 = 86, then 10 NOPs
    rig.send(cmds);
    CHECK(rig.gx.vertex_format().vat_a[1] == (kXyz | pos_fmt(kF32) | col0_fmt(5) | kTex0St | tex0_fmt(kS16)));
    CHECK(count(rig.gx, GxCommand::Primitive) == 1);
    CHECK(rig.gx.counters().primitives == 1);
    CHECK(rig.gx.counters().vertices == 3);
    CHECK(count(rig.gx, GxCommand::LoadCpReg) == 3);
    CHECK(count(rig.gx, GxCommand::LoadBpReg) == 1);
    CHECK(count(rig.gx, GxCommand::Nop) == 10);
    CHECK(rig.gx.pe().read16(kPeToken) == 0xBEEF);
    CHECK(rig.cp_read32(kCpDistance) == 0);
    CHECK(rig.cp_read32(kCpRptr) == 0x20060);

    // A vertex format the hardware does not define stops at the primitive.
    Cmds bad;
    bad.cp(0x72, col0_fmt(6)).primitive(0x92, 1, 0).pad();
    CHECK_THROWS_AS(rig.send(bad), BusError);
}

TEST_CASE("command crosses the FIFO end") {
    GxRig rig;
    rig.linked_fifo(0x20000, 0x20020);  // two blocks
    Cmds cmds;
    cmds.nop(58).xf(0x1000, 4).bp(0x47, 0x5A5A).pad();  // the XF load: bytes 58-78
    REQUIRE(cmds.b.size() == 96);
    // The first two blocks: the XF load's first 6 bytes are in the block at the end; it waits.
    rig.gx.write(std::span(cmds.b).first(64));
    CHECK(count(rig.gx, GxCommand::LoadXfReg) == 0);
    CHECK(count(rig.gx, GxCommand::Nop) == 58);
    CHECK(rig.cp_read32(kCpRptr) == 0x20000);  // the read pointer wrapped too
    CHECK(rig.cp_read32(kCpDistance) == 0);
    // The rest arrives at the base: the load runs once, whole, and the token after it.
    rig.gx.write(std::span(cmds.b).subspan(64));
    CHECK(count(rig.gx, GxCommand::LoadXfReg) == 1);
    CHECK(rig.gx.pe().read16(kPeToken) == 0x5A5A);
    CHECK(count(rig.gx, GxCommand::Nop) == 58 + 12);
    CHECK(rig.cp_read32(kCpRptr) == 0x20020);
    CHECK(rig.pi.fifo_write_pointer() == 0x20020);

    // A count field past 16 words is not a command the hardware takes.
    Cmds bad;
    bad.u8(0x10).u32(0x00101000).pad();
    CHECK_THROWS_AS(rig.send(bad), BusError);
}

TEST_CASE("CALL_DL parses a display list in RAM and returns") {
    GxRig rig;
    rig.linked_fifo(0x20000, 0x20FE0);
    rig.send(Cmds{}.cp(0x50, 1u << 9).cp(0x70, 0).pad());  // position direct, xy u8: 2 bytes

    SUBCASE("the list runs where the call is") {
        Cmds list;
        list.bp(0x47, 0x1111).primitive(0xB8, 2, 4).pad();  // a token, 2 points
        REQUIRE(list.b.size() == 32);
        rig.put(0x30000, list);
        rig.send(Cmds{}.call_dl(0x30000, 32).bp(0x47, 0x2222).pad());
        CHECK(rig.gx.pe().read16(kPeToken) == 0x2222);  // the list's token came first
        CHECK(count(rig.gx, GxCommand::CallDisplayList) == 1);
        CHECK(count(rig.gx, GxCommand::LoadBpReg) == 2);
        CHECK(rig.gx.counters().primitives == 1);
        CHECK(rig.gx.counters().vertices == 2);
        CHECK(count(rig.gx, GxCommand::Nop) == 20 + 20 + 18);  // the setup's, the list's, the call's
    }
    SUBCASE("a list at a cached or uncached address runs from its physical address") {
        rig.put(0x30000, Cmds{}.bp(0x47, 0x4444).pad());
        rig.send(Cmds{}.call_dl(0x80030000, 32).pad());  // GXCallDisplayList with a heap pointer
        CHECK(rig.gx.pe().read16(kPeToken) == 0x4444);
        rig.put(0x30000, Cmds{}.bp(0x47, 0x5555).pad());
        rig.send(Cmds{}.call_dl(0xC0030000, 32).pad());
        CHECK(rig.gx.pe().read16(kPeToken) == 0x5555);
        CHECK(count(rig.gx, GxCommand::CallDisplayList) == 2);
    }
    SUBCASE("address and size are 32-byte aligned") {
        rig.put(0x30000, Cmds{}.bp(0x47, 0x3333).pad());
        rig.send(Cmds{}.call_dl(0x3001F, 0x3F).pad());  // = 0x30000, 32 bytes
        CHECK(rig.gx.pe().read16(kPeToken) == 0x3333);
    }
    SUBCASE("a list that ends inside a command stops, naming the list") {
        Cmds list;
        list.nop(28).primitive(0xB8, 10, 1);  // 20 vertex bytes, only 1 in the list
        rig.put(0x30000, list);
        try {
            rig.send(Cmds{}.call_dl(0x30000, 32).pad());
            FAIL("no error");
        } catch (const BusError& e) {
            CHECK(e.word_or_address == 0x3001C);
            CHECK(std::string(e.what()).find("0x00030000") != std::string::npos);
        }
    }
    SUBCASE("a list inside a list stops") {
        rig.put(0x30000, Cmds{}.call_dl(0x30020, 32).pad());
        CHECK_THROWS_AS(rig.send(Cmds{}.call_dl(0x30000, 32).pad()), BusError);
    }
    SUBCASE("a list outside MEM1 stops with its address") {
        try {
            rig.send(Cmds{}.call_dl(0x017FFFE0, 64).pad());
            FAIL("no error");
        } catch (const BusError& e) {
            CHECK(e.word_or_address == 0x017FFFE0);
        }
    }
}

TEST_CASE("BP token and finish raise their PE interrupts") {
    GxRig rig;
    rig.linked_fifo(0x20000, 0x20FE0);
    rig.pi.write32(kPiMask, 1u << Pi::kPeToken | 1u << Pi::kPeFinish);
    auto& pe = rig.gx.pe();
    auto pending = [&](unsigned bit) { return (rig.pi.cause() >> bit & 1) != 0; };
    pe.write16(kPeCtrl, kTokenEnable | kFinishEnable);
    CHECK(pe.read16(kPeCtrl) == (kTokenEnable | kFinishEnable));

    // A token with interrupt: the token register and PI cause 9.
    rig.send(Cmds{}.bp(0x48, 0x1234).pad());
    CHECK(pe.read16(kPeToken) == 0x1234);
    CHECK(pending(Pi::kPeToken));
    CHECK(rig.pi.line());
    CHECK(pe.read16(kPeCtrl) == (kTokenEnable | kFinishEnable));  // the signal bits read 0
    pe.write16(kPeCtrl, kTokenEnable | kFinishEnable | kTokenAck);
    CHECK_FALSE(pending(Pi::kPeToken));
    CHECK_FALSE(rig.pi.line());

    // A token without interrupt only sets the register.
    rig.send(Cmds{}.bp(0x47, 0x5678).pad());
    CHECK(pe.read16(kPeToken) == 0x5678);
    CHECK_FALSE(pending(Pi::kPeToken));

    // Draw done: PI cause 10, acknowledged through bit 3.
    rig.send(Cmds{}.bp(0x45, 0x000002).pad());
    CHECK(pending(Pi::kPeFinish));
    CHECK_FALSE(pending(Pi::kPeToken));
    pe.write16(kPeCtrl, kTokenEnable | kFinishEnable | kFinishAck);
    CHECK_FALSE(pending(Pi::kPeFinish));

    // With the enables off the signal waits; enabling it raises the cause.
    pe.write16(kPeCtrl, 0);
    rig.send(Cmds{}.bp(0x48, 0x9999).bp(0x45, 0x02).pad());
    CHECK_FALSE(pending(Pi::kPeToken));
    CHECK_FALSE(pending(Pi::kPeFinish));
    pe.write16(kPeCtrl, kTokenEnable);
    CHECK(pending(Pi::kPeToken));
    CHECK_FALSE(pending(Pi::kPeFinish));
    pe.write16(kPeCtrl, kTokenEnable | kFinishEnable | kTokenAck | kFinishAck);  // both cleared at once
    CHECK_FALSE(pending(Pi::kPeToken));
    CHECK_FALSE(pending(Pi::kPeFinish));
    CHECK(rig.pi.interrupts(Pi::kPeToken) == 2);
    CHECK(rig.pi.interrupts(Pi::kPeFinish) == 1);

    // The BP mask (0xFE) applies to the next BP load only.
    rig.send(Cmds{}.bp(0xFE, 0x0000FF).bp(0x47, 0xABCD).pad());
    CHECK(pe.read16(kPeToken) == 0x56CD);  // 0x5678, the last 0x47 load, kept outside the mask
    CHECK(rig.gx.bp(0xFE) == 0xFFFFFF);
    rig.send(Cmds{}.bp(0x47, 0xABCD).pad());
    CHECK(pe.read16(kPeToken) == 0xABCD);
    CHECK(rig.gx.bp(0x47) == 0xABCD);

    // Draw done with another value is not modeled.
    CHECK_THROWS_AS(rig.send(Cmds{}.bp(0x45, 0x03).pad()), BusError);
}

TEST_CASE("RGB <-> YUV (BT.601): black and white come back exact") {
    CHECK(rgb_to_yuv(0, 0, 0).y == 16);
    CHECK(rgb_to_yuv(0, 0, 0).u == 128);
    CHECK(rgb_to_yuv(0, 0, 0).v == 128);
    CHECK(rgb_to_yuv(255, 255, 255).y == 235);
    CHECK(rgb_to_yuv(255, 255, 255).u == 128);
    CHECK(rgb_to_yuv(255, 255, 255).v == 128);
    CHECK(yuv_to_argb(16, 128, 128) == 0xFF000000u);
    CHECK(yuv_to_argb(235, 128, 128) == 0xFFFFFFFFu);
    const Yuv red = rgb_to_yuv(255, 0, 0);
    CHECK(red.y == 82);
    CHECK(red.u == 90);
    CHECK(red.v == 240);
}

namespace {
// A CPU EFB behind the backend interface: what an EFB copy reads and clears, and in what order
// ('R' read_color, 'C' clear).
struct FakeEfb final : gx::Backend {
    struct Clear {
        gx::Rect rect;
        std::uint32_t rgba, z;
        bool color, alpha, depth;
    };
    std::vector<std::uint32_t> color = std::vector<std::uint32_t>(gx::kEfbWidth * gx::kEfbHeight, 0xFF000000u);
    std::vector<std::uint32_t> depth = std::vector<std::uint32_t>(gx::kEfbWidth * gx::kEfbHeight, 0);
    std::string order;
    std::vector<gx::Rect> reads;
    std::vector<Clear> clears;

    std::uint32_t& at(int x, int y) { return color[static_cast<std::size_t>(y * gx::kEfbWidth + x)]; }
    void draw(const gx::DrawState&, std::span<const gx::ClipVertex>) override { order += 'D'; }
    void clear(gx::Rect r, std::uint32_t rgba, std::uint32_t z, bool c, bool a, bool d) override {
        order += 'C';
        clears.push_back({r, rgba, z, c, a, d});
        for (int y = r.y; y < r.y + r.height; ++y) {
            for (int x = r.x; x < r.x + r.width; ++x) {
                std::uint32_t& p = at(x, y);
                if (c) p = (p & 0xFF000000u) | (rgba & 0x00FFFFFFu);
                if (a) p = (p & 0x00FFFFFFu) | (rgba & 0xFF000000u);
                if (d) depth[static_cast<std::size_t>(y * gx::kEfbWidth + x)] = z;
            }
        }
    }
    void read_color(gx::Rect r, std::span<std::uint32_t> out) override {
        order += 'R';
        reads.push_back(r);
        REQUIRE(out.size() == static_cast<std::size_t>(r.width * r.height));
        for (int y = 0; y < r.height; ++y)
            for (int x = 0; x < r.width; ++x) out[static_cast<std::size_t>(y * r.width + x)] = at(r.x + x, r.y + y);
    }
    void read_depth(gx::Rect, std::span<std::uint32_t>) override { order += 'Z'; }
    gx::TextureHandle texture(const gx::TextureKey&, int, int, std::span<const std::uint32_t>) override { return {}; }
};
constexpr std::uint32_t kToXfb = 1u << 14, kClear = 1u << 11, kScaleInvert = 1u << 10;
constexpr std::uint32_t kRedPixel = 0xFF0000FFu;  // 0xAABBGGRR
// Dolphin's XFB encoding of a red pair, and of black and white (see test_efb_copy.cpp).
const Yuv kRedYuv{82, 90, 239}, kBlackYuv{16, 128, 128}, kWhiteYuv{235, 128, 128};

// An 8x3 rectangle at (0, 0) to the XFB at 0x40000, 32 bytes per row, y scale 1, the SDK's
// non-antialiased copy filter (0, 0, 21, 22, 21, 0, 0: sum 64), clear colour r g b (alpha
// 0xFF), clear depth 0x123456, colour/alpha/depth updates on, the RGB8_Z24 pixel format.
Cmds copy_setup(std::uint32_t r, std::uint32_t g, std::uint32_t b) {
    Cmds c;
    c.bp(0x4F, 0xFF00 | r).bp(0x50, g << 8 | b).bp(0x51, 0x123456).bp(0x49, 0).bp(0x4A, 7 | 2u << 10);
    c.bp(0x4B, 0x40000 >> 5).bp(0x4D, 1).bp(0x4E, 0x100).bp(0x53, 21u << 12 | 22u << 18).bp(0x54, 21);
    c.bp(0x41, 0x18).bp(0x40, 0x10).bp(0x43, 0);
    return c;
}
}  // namespace

TEST_CASE("an EFB copy reads the EFB through the backend, writes the XFB, then clears the EFB") {
    GxRig rig;
    FakeEfb efb;
    rig.gx.set_backend(&efb);
    rig.linked_fifo(0x20000, 0x20FE0);
    std::fill(rig.ram.begin() + 0x40000, rig.ram.begin() + 0x40200, std::uint8_t{0xAA});
    for (int y = 0; y < 3; ++y)
        for (int x = 0; x < 8; ++x) efb.at(x, y) = kRedPixel;
    const gx::Rect rect{0, 0, 8, 3};

    SUBCASE("with clear: the XFB gets the EFB, then the rectangle is cleared") {
        rig.send(copy_setup(255, 255, 255).bp(0x52, kToXfb | kClear).pad());
        CHECK(efb.order == "RC");
        REQUIRE(efb.reads.size() == 1);
        CHECK(efb.reads[0] == rect);
        for (std::uint32_t row = 0; row < 3; ++row) {
            CHECK(row_is(rig.ram, 0x40000 + row * 32, yuv_row(kRedYuv, 8)));
            CHECK(all_bytes(rig.ram, 0x40000 + row * 32 + 16, 16, 0xAA));  // past the width
        }
        CHECK(all_bytes(rig.ram, 0x40060, 32, 0xAA));  // past the height
        REQUIRE(efb.clears.size() == 1);
        const FakeEfb::Clear& c = efb.clears[0];
        CHECK(c.rect == rect);
        CHECK(c.rgba == 0xFFFFFFFFu);
        CHECK(c.z == 0x123456u);
        CHECK(c.color);
        CHECK_FALSE(c.alpha);  // RGB8_Z24 has no alpha
        CHECK(c.depth);
        CHECK(efb.at(7, 2) == 0xFFFFFFFFu);
        CHECK(efb.at(8, 0) == 0xFF000000u);  // outside the rectangle

        // A second copy now shows the clear colour.
        rig.send(Cmds{}.bp(0x52, kToXfb).pad());
        CHECK(row_is(rig.ram, 0x40000, yuv_row(kWhiteYuv, 8)));
        CHECK(efb.order == "RCR");
    }
    SUBCASE("without clear: the XFB gets the EFB, the EFB stays") {
        rig.send(copy_setup(255, 255, 255).bp(0x52, kToXfb).pad());
        CHECK(efb.order == "R");
        CHECK(row_is(rig.ram, 0x40040, yuv_row(kRedYuv, 8)));
        CHECK(efb.at(0, 0) == kRedPixel);
    }
    SUBCASE("a copy to a texture encodes the EFB at the destination, then clears") {
        // Format field 1: R8 (I8, 8x4 blocks of 32 bytes). The 8x3 rectangle pads to 4 rows,
        // read with the rows around them for the copy filter: EFB rows 0..4.
        rig.send(copy_setup(255, 255, 255).bp(0x52, 1u << 3 | kClear).pad());
        CHECK(efb.order == "RC");
        REQUIRE(efb.reads.size() == 1);
        CHECK(efb.reads[0] == gx::Rect{0, 0, 8, 5});
        // The SDK's filter weighs only the row itself (21 + 22 + 21 = 64): rows 0..2 red, 255;
        // row 3, the padding, the black EFB below the rectangle.
        CHECK(all_bytes(rig.ram, 0x40000, 24, 255));
        CHECK(all_bytes(rig.ram, 0x40018, 8, 0));
        CHECK(all_bytes(rig.ram, 0x40020, 0x1E0, 0xAA));

        // With the deflicker filter (8, 8, 10, 12, 10, 8, 8): above 16, row 32, below 16. Row 2
        // has black below: (48 * 255) >> 6 = 191; row 3 red above: (16 * 255) >> 6 = 63.
        rig.send(Cmds{}.bp(0x53, 8u | 8u << 6 | 10u << 12 | 12u << 18).bp(0x54, 10u | 8u << 6 | 8u << 12)
                     .bp(0x52, 1u << 3).pad());
        CHECK(all_bytes(rig.ram, 0x40000, 16, 255));
        CHECK(all_bytes(rig.ram, 0x40010, 8, 191));
        CHECK(all_bytes(rig.ram, 0x40018, 8, 63));
        rig.send(copy_setup(255, 255, 255).pad());
        REQUIRE(efb.clears.size() == 1);
        CHECK(efb.clears[0].rect == rect);

        // No stride: nothing is copied (Dolphin's destStride != 0); the clear still runs.
        rig.send(Cmds{}.bp(0x4D, 0).bp(0x52, 1u << 3 | kClear).pad());
        CHECK(efb.order == "RCRC");
        // A copy format without a texture format stops the GX.
        CHECK_THROWS_AS(rig.send(Cmds{}.bp(0x4D, 1).bp(0x52, 13u << 3).pad()), BusError);
    }
    SUBCASE("at an offset, the rectangle is clamped to the EFB") {
        rig.send(copy_setup(0, 0, 0).bp(0x49, 600 | 10u << 10).bp(0x4A, 63 | 0u << 10).bp(0x52, kToXfb | kClear).pad());
        REQUIRE(efb.reads.size() == 1);
        CHECK(efb.reads[0] == gx::Rect{600, 10, 40, 1});
        CHECK(efb.clears[0].rect == gx::Rect{600, 10, 40, 1});
        CHECK(row_is(rig.ram, 0x40000, yuv_row(kBlackYuv, 40)));
        CHECK(all_bytes(rig.ram, 0x40000 + 80, 16, 0xAA));  // one row (height 1), 40 pixels
    }
    SUBCASE("an origin outside the EFB does nothing at all") {
        rig.send(copy_setup(0, 0, 0).bp(0x49, 640).bp(0x52, kToXfb | kClear).pad());
        rig.send(Cmds{}.bp(0x49, 528u << 10).bp(0x52, kToXfb | kClear).pad());
        CHECK(efb.order.empty());
        CHECK(all_bytes(rig.ram, 0x40000, 0x200, 0xAA));
    }
    SUBCASE("the y scale stretches the rows") {
        // GXSetDispCopyYScale(2.0): 0x4E = 256 / 2 with scale_invert, so 1 + 2 * 2 rows.
        rig.send(copy_setup(0, 0, 0).bp(0x4E, 0x80).bp(0x52, kToXfb | kScaleInvert).pad());
        for (std::uint32_t row = 0; row < 5; ++row) CHECK(row_is(rig.ram, 0x40000 + row * 32, yuv_row(kRedYuv, 8)));
        CHECK(all_bytes(rig.ram, 0x400A0, 32, 0xAA));
        CHECK_THROWS_AS(rig.send(Cmds{}.bp(0x4E, 0).bp(0x52, kToXfb | kScaleInvert).pad()), BusError);
    }
    SUBCASE("a stride of 0 writes no XFB, but the clear still runs") {
        rig.send(copy_setup(0, 0, 0).bp(0x4D, 0).bp(0x52, kToXfb | kClear).pad());
        CHECK(efb.order == "C");
        CHECK(all_bytes(rig.ram, 0x40000, 0x200, 0xAA));
    }
    SUBCASE("copy filter coefficients of 0 (never set) give black, as the hardware") {
        rig.send(copy_setup(0, 0, 0).bp(0x53, 0).bp(0x54, 0).bp(0x52, kToXfb).pad());
        CHECK(row_is(rig.ram, 0x40000, yuv_row(kBlackYuv, 8)));
    }
    SUBCASE("the clear follows the update bits and the pixel format") {
        // RGBA6_Z24: alpha too, each channel to 6 bits; depth update off.
        rig.send(copy_setup(0x13, 0x57, 0x9B).bp(0x4F, 0x7F13).bp(0x43, 1).bp(0x40, 0).bp(0x52, kClear).pad());
        REQUIRE(efb.clears.size() == 1);
        CHECK(efb.clears[0].rgba == 0x7D9A5510u);
        CHECK(efb.clears[0].color);
        CHECK(efb.clears[0].alpha);
        CHECK_FALSE(efb.clears[0].depth);
        // RGB565_Z16: 5-6-5 colour, opaque, 16-bit depth; alpha update off by the format.
        rig.send(Cmds{}.bp(0x43, 2).bp(0x40, 0x10).bp(0x41, 0x08).bp(0x52, kClear).pad());
        REQUIRE(efb.clears.size() == 2);
        CHECK(efb.clears[1].rgba == 0xFF9C5510u);
        CHECK(efb.clears[1].z == 0x123412u);
        CHECK(efb.clears[1].color);
        CHECK_FALSE(efb.clears[1].alpha);
        CHECK(efb.clears[1].depth);
        // Nothing to update: no clear.
        rig.send(Cmds{}.bp(0x41, 0).bp(0x40, 0).bp(0x52, kClear).pad());
        CHECK(efb.clears.size() == 2);
    }
    SUBCASE("an XFB area past MEM1 stops with its address, before reading or writing") {
        try {
            rig.send(copy_setup(255, 255, 255).bp(0x4B, 0x017FFFC0 >> 5).bp(0x52, kToXfb | kClear).pad());
            FAIL("no error");
        } catch (const BusError& e) {
            CHECK(e.word_or_address == 0x017FFFC0);
        }
        CHECK(all_bytes(rig.ram, 0x017FFFC0, 0x40, 0x00));  // nothing written
        CHECK(efb.order.empty());
    }
    SUBCASE("an XFB copy of the depth (pixel format Z24) is not modelled") {
        CHECK_THROWS_AS(rig.send(copy_setup(0, 0, 0).bp(0x43, 3).bp(0x52, kToXfb).pad()), BusError);
    }
}

// Twilight Princess asks for the depth where the sun is, to know whether something hides it.
TEST_CASE("the Gekko reads and writes EFB pixels through their window") {
    struct Pixels final : gx::Backend {
        std::vector<std::uint32_t> color = std::vector<std::uint32_t>(640 * 528, 0xFF000000), depth = std::vector<std::uint32_t>(640 * 528);
        void draw(const gx::DrawState&, std::span<const gx::ClipVertex>) override {}
        void clear(gx::Rect r, std::uint32_t rgba, std::uint32_t z, bool c, bool a, bool d) override {
            auto& pixel = color[static_cast<std::size_t>(r.y * 640 + r.x)];
            if (c) pixel = (pixel & 0xFF000000) | (rgba & 0xFFFFFF);
            if (a) pixel = (pixel & 0xFFFFFF) | (rgba & 0xFF000000);
            if (d) depth[static_cast<std::size_t>(r.y * 640 + r.x)] = z;
        }
        void read_color(gx::Rect r, std::span<std::uint32_t> p) override { p[0] = color[static_cast<std::size_t>(r.y * 640 + r.x)]; }
        void read_depth(gx::Rect r, std::span<std::uint32_t> p) override { p[0] = depth[static_cast<std::size_t>(r.y * 640 + r.x)]; }
        gx::TextureHandle texture(const gx::TextureKey&, int, int, std::span<const std::uint32_t>) override { return {1}; }
    } pixels;
    GxRig rig;
    rig.gx.set_backend(&pixels);
    rig.linked_fifo(0x20000, 0x20FE0);
    Memory memory;
    CHECK_THROWS_AS(memory.read32(0x08000000), BusError);
    memory.set_efb(&rig.gx.efb());
    const auto at = [](std::uint32_t x, std::uint32_t y) { return 0x08000000u | y << 12 | x << 2; };
    constexpr std::uint32_t kZ = 1u << 22;
    const auto format = [&](std::uint32_t f) { rig.send(Cmds{}.bp(0x43, f).pad()); };
    const auto alpha_read = [&](std::uint16_t mode) { rig.gx.pe().write16(0x08, mode); };

    pixels.depth[200 * 640 + 300] = 0x123456;
    pixels.color[527 * 640 + 639] = 0x80112233;  // ABGR
    format(0);  // RGB8_Z24
    CHECK(memory.read32(at(300, 200) | kZ) == 0x123456);
    CHECK(memory.read32(at(299, 200) | kZ) == 0);
    alpha_read(2);
    CHECK(memory.read32(at(639, 527)) == 0xFF332211);
    alpha_read(0);
    CHECK(memory.read32(at(639, 527)) == 0x00332211);
    format(1);  // RGBA6_Z24
    alpha_read(2);
    CHECK(memory.read32(at(639, 527)) == 0x82302010);
    alpha_read(1);
    CHECK(memory.read32(at(639, 527)) == 0xFF302010);
    format(2);  // RGB565_Z16
    CHECK(memory.read32(at(639, 527)) == 0xFF312010);
    CHECK(memory.read32(at(300, 200) | kZ) == 0x1234);

    format(0);
    memory.write32(at(10, 20), 0x40102030);
    CHECK(pixels.color[20 * 640 + 10] == 0x40302010);
    CHECK(pixels.depth[20 * 640 + 10] == 0);
    memory.write32(at(10, 20) | kZ, 0xFFABCDEF);
    CHECK(pixels.color[20 * 640 + 10] == 0x40302010);
    CHECK(pixels.depth[20 * 640 + 10] == 0xABCDEF);
    // With deferred copies a backend that cannot fetch without waiting is asked each time.
    std::vector<std::uint8_t> ram(0x4000);
    gx::DeferredCopies deferred(pixels, ram);
    rig.gx.set_deferred_copies(&deferred);
    for (std::uint32_t i = 0; i < 4; ++i) {
        pixels.depth[200 * 640 + 300 + i] = 0x1000 + i;
        CHECK(memory.read32(at(300 + i, 200) | kZ) == 0x1000 + i);
        rig.gx.end_field();
    }
    rig.gx.set_deferred_copies(nullptr);
    // Beyond the EFB, and other widths.
    CHECK(memory.read32(at(640, 0)) == 0);
    CHECK(memory.read32(at(0, 528)) == 0);
    memory.write32(at(0, 528), 1);
    CHECK_THROWS_AS(memory.read16(at(0, 0)), BusError);
}

TEST_CASE("without a backend the FIFO copies the null backend's black") {
    GxRig rig;
    rig.linked_fifo(0x20000, 0x20FE0);
    std::fill(rig.ram.begin() + 0x40000, rig.ram.begin() + 0x40200, std::uint8_t{0xAA});
    rig.send(copy_setup(255, 255, 255).bp(0x52, kToXfb | kClear).pad());
    for (std::uint32_t row = 0; row < 3; ++row) CHECK(row_is(rig.ram, 0x40000 + row * 32, yuv_row(kBlackYuv, 8)));
    CHECK(all_bytes(rig.ram, 0x40060, 32, 0xAA));
}

TEST_CASE("multi-word LOAD_XF and LOAD_INDX reach the GX state") {
    GxRig rig;
    rig.linked_fifo(0x20000, 0x20FE0);
    // Three words to position matrix 0, row 0.
    Cmds c;
    c.u8(0x10).u32(2u << 16 | 0x0000).u32(0x3F800000).u32(0x40000000).u32(0x40400000);
    // Array 12 (LOAD_INDX_A): base 0x30000, stride 0x30. Index 2, four words, to XF 0x0010.
    c.cp(0xAC, 0x30000).cp(0xBC, 0x30);
    for (std::uint32_t i = 0; i < 4; ++i) {
        const std::uint32_t v = 0x11223300u + i, at = 0x30060 + 4 * i;
        rig.ram[at] = static_cast<std::uint8_t>(v >> 24);
        rig.ram[at + 1] = static_cast<std::uint8_t>(v >> 16);
        rig.ram[at + 2] = static_cast<std::uint8_t>(v >> 8);
        rig.ram[at + 3] = static_cast<std::uint8_t>(v);
    }
    c.u8(0x20).u32(2u << 16 | 3u << 12 | 0x0010);
    rig.send(c.pad());
    const gx::State& s = rig.gx.state();
    CHECK(s.xf(0x0000) == 0x3F800000u);
    CHECK(s.xf(0x0001) == 0x40000000u);
    CHECK(s.xf(0x0002) == 0x40400000u);
    CHECK(s.xf(0x0003) == 0);
    CHECK(s.xf_float(0x0002) == 3.0f);
    for (std::uint16_t i = 0; i < 4; ++i) CHECK(s.xf(static_cast<std::uint16_t>(0x0010 + i)) == 0x11223300u + i);
    CHECK(s.xf(0x000F) == 0);
    CHECK(s.xf(0x0014) == 0);
    CHECK(count(rig.gx, GxCommand::LoadXfReg) == 1);
    CHECK(count(rig.gx, GxCommand::LoadIndexed) == 1);
}

TEST_CASE("an unknown command opcode stops with its address") {
    GxRig rig;
    rig.linked_fifo(0x50000, 0x50FE0);
    try {
        rig.send(Cmds{}.nop(5).u8(kJunk).pad());
        FAIL("no error");
    } catch (const BusError& e) {
        CHECK(e.word_or_address == 0x50005);
        CHECK(std::string(e.what()).find("0x18") != std::string::npos);
        CHECK(std::string(e.what()).find("0x00050005") != std::string::npos);
    }

    // The offending command stays queued: more data runs into the same error, and the commands
    // before it are not run again.
    CHECK(count(rig.gx, GxCommand::Nop) == 5);
    try {
        rig.send(Cmds{}.nop(32));
        FAIL("no error");
    } catch (const BusError& e) {
        CHECK(e.word_or_address == 0x50005);
    }
    CHECK(count(rig.gx, GxCommand::Nop) == 5);

    // In a display list, the address is the list's byte.
    GxRig rig2;
    rig2.linked_fifo(0x50000, 0x50FE0);
    rig2.put(0x31000, Cmds{}.nop(3).u8(0x44).pad());  // Dolphin's "unknown metrics" is not modeled
    try {
        rig2.send(Cmds{}.call_dl(0x31000, 32).pad());
        FAIL("no error");
    } catch (const BusError& e) {
        CHECK(e.word_or_address == 0x31003);
    }
}

TEST_CASE("CP status, watermarks and the breakpoint interrupt") {
    GxRig rig;
    rig.linked_fifo(0x60000, 0x607E0);  // 64 blocks
    rig.pi.write32(kPiMask, 1u << Pi::kCp);
    auto cp_pending = [&] { return (rig.pi.cause() >> Pi::kCp & 1) != 0; };
    auto& cp = rig.gx.cp();
    CHECK(rig.status() == (kReadIdle | kCommandIdle));
    CHECK(cp.read16(kCpCtrl) == (kGpRead | kGpLink));
    CHECK(rig.cp_read32(kCpBase) == 0x60000);
    CHECK(rig.cp_read32(kCpEnd) == 0x607E0);
    // The pointers are physical and 32-byte aligned (LO & 0xFFE0, HI & 0x03FF).
    rig.cp_write32(kCpHiMark, 0xFFFFFFFF);
    CHECK(rig.cp_read32(kCpHiMark) == 0x03FFFFE0);
    rig.cp_write32(kCpHiMark, 0x40);

    SUBCASE("the low watermark: distance below it, interrupt when enabled") {
        rig.cp_write32(kCpLoMark, 0x40);
        CHECK(rig.status() == (kLoMark | kReadIdle | kCommandIdle));
        CHECK_FALSE(cp_pending());
        cp.write16(kCpCtrl, kGpRead | kGpLink | kUnderflowInt);
        CHECK(cp_pending());
        cp.write16(kCpClear, 0x3);  // accepted; the condition still holds
        CHECK(cp_pending());
        cp.write16(kCpCtrl, kGpRead | kGpLink);
        CHECK_FALSE(cp_pending());
    }
    SUBCASE("the breakpoint stops the reads, the high watermark rises, releasing drains it") {
        rig.cp_write32(kCpBreakpoint, 0x60040);
        cp.write16(kCpCtrl, kGpRead | kGpLink | kBpEnable | kBpInt | kOverflowInt);
        rig.send(Cmds{}.nop(64));  // two blocks, read up to the breakpoint
        CHECK(count(rig.gx, GxCommand::Nop) == 64);
        CHECK(rig.cp_read32(kCpRptr) == 0x60040);
        CHECK(rig.status() == (kAtBreakpoint | kReadIdle | kCommandIdle));
        CHECK(cp_pending());
        rig.send(Cmds{}.nop(96));  // three more blocks wait: 96 > the 64-byte high mark
        CHECK(count(rig.gx, GxCommand::Nop) == 64);
        CHECK(rig.cp_read32(kCpDistance) == 96);
        CHECK(rig.status() == (kHiMark | kAtBreakpoint | kCommandIdle));
        // Releasing the breakpoint reads the rest.
        cp.write16(kCpCtrl, kGpRead | kGpLink | kOverflowInt);
        CHECK(count(rig.gx, GxCommand::Nop) == 160);
        CHECK(rig.cp_read32(kCpDistance) == 0);
        CHECK(rig.status() == (kReadIdle | kCommandIdle));
        CHECK_FALSE(cp_pending());
    }
    SUBCASE("with reading off, nothing is read and no CP interrupt is raised") {
        cp.write16(kCpCtrl, kGpLink | kOverflowInt);
        rig.send(Cmds{}.nop(96));
        CHECK(count(rig.gx, GxCommand::Nop) == 0);
        CHECK(rig.status() == (kHiMark | kCommandIdle));
        CHECK_FALSE(cp_pending());
        cp.write16(kCpCtrl, kGpRead | kGpLink | kOverflowInt);  // turning reading on reads it
        CHECK(count(rig.gx, GxCommand::Nop) == 96);
        CHECK_FALSE(cp_pending());
    }
    SUBCASE("not linked: the CPU sets the CP's pointers and distance, the distance write runs it") {
        cp.write16(kCpCtrl, 0);
        rig.put(0x60000, Cmds{}.bp(0x47, 0x7777).pad());
        cp.write16(kCpCtrl, kGpRead);
        rig.cp_write32(kCpWptr, 0x60020);
        CHECK(rig.gx.pe().read16(kPeToken) == 0);
        rig.cp_write32(kCpDistance, 0x20);  // HI last: the CP reads
        CHECK(rig.gx.pe().read16(kPeToken) == 0x7777);
        CHECK(rig.cp_read32(kCpRptr) == 0x60020);
        // The pipe writes the PI's FIFO; unlinked, the CP's pointers stay.
        rig.send(Cmds{}.nop(32));
        CHECK(rig.cp_read32(kCpWptr) == 0x60020);
        CHECK(rig.cp_read32(kCpDistance) == 0);
    }
    // Registers nobody models, and 32-bit accesses, stop the machine.
    CHECK_THROWS_AS(cp.read16(0x40), BusError);
    CHECK(cp.read16(kCpClear) == 0);  // Dolphin: reads a constant 0
    cp.write16(0x06, 0xFFFF);          // PERF_SELECT: stored, 3 bits
    CHECK(cp.read16(0x06) == 0x0007);
    CHECK_THROWS_AS(cp.write16(kCpStatus, 0), BusError);
    CHECK_THROWS_AS(cp.read32(kCpBase), BusError);
    CHECK_THROWS_AS(cp.write32(kCpBase, 0), BusError);
    CHECK_THROWS_AS(rig.gx.pe().read16(0x10), BusError);  // bounding box
    CHECK_THROWS_AS(rig.gx.pe().write16(kPeToken, 0), BusError);
    CHECK_THROWS_AS(rig.gx.pe().read32(kPeCtrl), BusError);
    rig.gx.pe().write16(0x00, 0x1234);  // ZCONF: stored
    CHECK(rig.gx.pe().read16(0x00) == 0x1234);
}

// As Spider-Man 2 does: a frame piles up behind the breakpoint, which then moves to its end.
TEST_CASE("the CP reads up to a breakpoint on its thread while the guest goes on") {
    GxRig plain, threaded;
    threaded.gx.start_thread(threaded.ram);
    std::uint32_t seed = 7;
    const auto random = [&](std::uint32_t n) { return (seed = seed * 1664525 + 1013904223) / 65536 % n; };
    for (auto* rig : {&plain, &threaded}) {
        rig->linked_fifo(0x60000, 0x67FE0);
        rig->pi.write32(kPiMask, 1u << Pi::kCp);
        rig->cp_write32(kCpHiMark, 0x7000);
        rig->gx.pe().write16(kPeCtrl, kTokenEnable | kFinishEnable);
    }
    std::uint32_t end = 0x60000;  // where the last frame ends
    constexpr std::uint16_t kRunning = kGpRead | kGpLink | kBpEnable | kBpInt;
    const auto cause = [](GxRig& rig, unsigned bit) { return (rig.pi.cause() >> bit & 1) != 0; };
    for (auto* rig : {&plain, &threaded}) {
        rig->cp_write32(kCpBreakpoint, end);
        rig->gx.cp().write16(kCpCtrl, kRunning);
    }
    for (int frame = 0; frame < 300; ++frame) {
        CAPTURE(frame);
        Cmds commands;
        const auto token = random(0x10000);
        for (auto n = random(40); n > 0; --n) commands.nop(static_cast<int>(random(64))).bp(0x47, random(0x10000));
        commands.bp(0x48, token);
        if (random(2)) commands.bp(0x45, 2);
        commands.pad();
        for (auto* rig : {&plain, &threaded}) rig->send(commands);
        const auto behind = plain.cp_read32(kCpDistance);
        CHECK(threaded.cp_read32(kCpDistance) == behind);
        end = plain.cp_read32(kCpWptr);
        CHECK(threaded.cp_read32(kCpWptr) == end);
        Cmds more;  // the next frame begins at once
        more.bp(0x47, 0x1234).nop(static_cast<int>(random(900))).pad();
        for (auto* rig : {&plain, &threaded}) {
            rig->gx.cp().write16(kCpCtrl, kRunning & ~kGpRead & ~kBpInt);
            rig->cp_write32(kCpBreakpoint, end);
            rig->gx.cp().write16(kCpCtrl, kRunning);
            rig->send(more);
            // The interrupt comes with nothing but the guest running.
            for (int i = 0; i < 100'000'000 && !cause(*rig, Pi::kCp); ++i) rig->gx.poll();
            REQUIRE(cause(*rig, Pi::kCp));
            CHECK(cause(*rig, Pi::kPeToken));
        }
        CHECK(cause(threaded, Pi::kPeFinish) == cause(plain, Pi::kPeFinish));
        CHECK(threaded.gx.pe().read16(kPeToken) == plain.gx.pe().read16(kPeToken));
        CHECK(threaded.cp_read32(kCpRptr) == end);
        CHECK(threaded.cp_read32(kCpDistance) == plain.cp_read32(kCpDistance));
        CHECK(count(threaded.gx, GxCommand::Nop) == count(plain.gx, GxCommand::Nop));
        for (auto* rig : {&plain, &threaded}) rig->gx.pe().write16(kPeCtrl, kTokenEnable | kFinishEnable | kTokenAck | kFinishAck);
    }
    // A FIFO that fills up meanwhile says so.
    for (auto* rig : {&plain, &threaded}) {
        rig->cp_write32(kCpHiMark, 0x400);
        rig->gx.cp().write16(kCpCtrl, kRunning | kOverflowInt);
        rig->send(Cmds{}.nop(0x800));
        CHECK(cause(*rig, Pi::kCp));
        CHECK((rig->status() & kHiMark) != 0);
    }
    threaded.gx.stop_thread();
}

// A game asks how much room the FIFO has before each batch. On the console the pointer moves while
// it does: the answer must not wait for the whole frame before.
TEST_CASE("the guest sees how far the CP has read without waiting for it") {
    GxRig rig;
    std::atomic<bool> stopped{false}, go_on{false}, waited{false};
    rig.gx.set_bp_sink([&](std::uint32_t) {  // 0x66 in the FIFO: the thread stays there
        stopped = true;
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!go_on && !waited) {
            if (std::chrono::steady_clock::now() > limit) waited = true;
            std::this_thread::yield();
        }
    });
    rig.gx.start_thread(rig.ram);
    constexpr std::uint32_t kBase = 0x50000, kLast = 0x6FFE0, kSize = kLast - kBase + 32;
    rig.linked_fifo(kBase, kLast);
    rig.cp_write32(kCpHiMark, kSize - 0x1000);
    constexpr std::uint16_t kRunning = kGpRead | kGpLink | kBpEnable | kBpInt;
    std::uint32_t at = kBase;
    const auto advance = [&](std::uint32_t bytes) { return at = kBase + (at - kBase + bytes) % kSize; };
    rig.cp_write32(kCpBreakpoint, at);
    rig.gx.cp().write16(kCpCtrl, kRunning);
    // Frames of 0xA000 in a ring of 0x20000: the reads cross 64 KiB and the end.
    for (int frame = 0; frame < 20; ++frame) {
        CAPTURE(frame);
        stopped = go_on = false;
        const auto start = at;
        rig.send(Cmds{}.nop(0x8000).bp(0x66, 0).nop(0x2000 - 5));
        const auto end = advance(0xA000);
        rig.gx.cp().write16(kCpCtrl, kRunning & ~kGpRead & ~kBpInt);
        rig.cp_write32(kCpBreakpoint, end);
        rig.gx.cp().write16(kCpCtrl, kRunning);
        while (!stopped) std::this_thread::yield();
        const auto there = kBase + (start - kBase + 0x8000) % kSize;
        CHECK(rig.cp_read32(kCpRptr) == there);
        CHECK(rig.cp_read32(kCpDistance) == 0x2000);
        rig.send(Cmds{}.nop(0x800));
        CHECK(rig.cp_read32(kCpDistance) == 0x2800);
        CHECK(rig.cp_read32(kCpRptr) == there);
        CHECK_FALSE(waited);
        go_on = true;
        CHECK(rig.cp_read32(kCpWptr) == advance(0x800));  // any other register does wait
        CHECK(rig.cp_read32(kCpRptr) == end);
        CHECK(rig.cp_read32(kCpDistance) == 0x800);
        // What is behind the breakpoint goes with the next frame; read it now.
        go_on = true;
        rig.gx.cp().write16(kCpCtrl, kRunning & ~kGpRead & ~kBpInt);
        rig.cp_write32(kCpBreakpoint, at);
        rig.gx.cp().write16(kCpCtrl, kRunning);
        CHECK(rig.cp_read32(kCpWptr) == at);
    }
    // Asked over and over with nothing written in between, the guest is waiting: until it is read.
    const auto pile_up = [&](std::uint32_t bytes) {
        stopped = go_on = false;
        rig.send(Cmds{}.bp(0x66, 0).nop(static_cast<int>(bytes - 5)));
        const auto end = advance(bytes);
        rig.gx.cp().write16(kCpCtrl, kRunning & ~kGpRead & ~kBpInt);
        rig.cp_write32(kCpBreakpoint, end);
        rig.gx.cp().write16(kCpCtrl, kRunning);
        while (!stopped) std::this_thread::yield();
    };
    const auto release_soon = [&] {
        return std::thread([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            go_on = true;
        });
    };
    pile_up(0x1000);
    for (int i = 0; i < 4; ++i) CHECK(rig.cp_read32(kCpDistance) == 0x1000);
    auto soon = release_soon();
    int asked = 0;
    while (asked < 100 && rig.cp_read32(kCpDistance) != 0) ++asked;
    CHECK(asked < 100);
    soon.join();
    // And with little room left it has to know exactly.
    pile_up(kSize - 0x2000);
    soon = release_soon();
    CHECK(rig.cp_read32(kCpDistance) == 0);
    soon.join();
    CHECK_FALSE(waited);
    rig.gx.stop_thread();
}

TEST_CASE("the guest answers a token's interrupt while the CP reads on") {
    GxRig rig;
    std::atomic<bool> go_on{false}, waited{false};
    rig.gx.set_bp_sink([&](std::uint32_t command) {
        if (command >> 24 != 0x66) return;
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!go_on && !waited) {
            if (std::chrono::steady_clock::now() > limit) waited = true;
            std::this_thread::yield();
        }
    });
    rig.gx.start_thread(rig.ram);
    rig.linked_fifo(0x60000, 0x67FE0);
    rig.pi.write32(kPiMask, 1u << Pi::kPeToken);
    rig.gx.pe().write16(kPeCtrl, kTokenEnable | kFinishEnable);
    constexpr std::uint16_t kRunning = kGpRead | kGpLink | kBpEnable | kBpInt;
    const auto cause = [&](unsigned bit) { return (rig.pi.cause() >> bit & 1) != 0; };
    std::uint32_t end = 0x60000;
    rig.cp_write32(kCpBreakpoint, end);
    rig.gx.cp().write16(kCpCtrl, kRunning);
    for (std::uint32_t frame = 0; frame < 10; ++frame) {
        CAPTURE(frame);
        go_on = false;
        rig.send(Cmds{}.bp(0x48, 0x100 + frame).bp(0x66, 0).bp(0x47, 0x200 + frame).pad());
        end += 32;
        rig.gx.cp().write16(kCpCtrl, kRunning & ~kGpRead & ~kBpInt);
        rig.cp_write32(kCpBreakpoint, end);
        rig.gx.cp().write16(kCpCtrl, kRunning);
        for (int i = 0; i < 100'000'000 && !cause(Pi::kPeToken); ++i) rig.gx.poll();
        REQUIRE(cause(Pi::kPeToken));
        CHECK(rig.gx.pe().read16(kPeToken) == 0x100 + frame);
        CHECK(rig.gx.pe().read16(kPeCtrl) == (kTokenEnable | kFinishEnable));
        rig.gx.pe().write16(kPeCtrl, kTokenEnable | kFinishEnable | kTokenAck);
        CHECK_FALSE(cause(Pi::kPeToken));
        CHECK_FALSE(waited);
        go_on = true;
        // Without an interrupt to answer, it wants to know what comes of all it has sent.
        CHECK(rig.gx.pe().read16(kPeToken) == 0x200 + frame);
    }
    rig.gx.stop_thread();
}

// Mario Sunshine looks at the CP's pointers twice a frame and sends a token after each part of the
// picture, and reads neither to wait for the vertices.
TEST_CASE("the guest goes on after a token, and sees the CP's pointers before the vertices are loaded") {
    GxRig rig;
    std::atomic<bool> go_on{false};
    std::atomic<int> loads{0};
    const auto hold = [&] {
        ++loads;
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!go_on && std::chrono::steady_clock::now() < limit) std::this_thread::yield();
    };
    rig.gx.set_raw_sink({[](const gx::RawBatch&, bool) {}, hold});
    rig.gx.start_thread(rig.ram);
    rig.linked_fifo(0x60000, 0x67FE0);
    const auto start = std::chrono::steady_clock::now();
    const auto in_time = [&] { return std::chrono::steady_clock::now() - start < std::chrono::seconds(4); };

    SUBCASE("the pointers") {
        rig.send(Cmds{}.nop(0x400));
        CHECK(rig.cp_read32(kCpRptr) == 0x60400);
        CHECK(rig.cp_read32(kCpWptr) == 0x60400);
        CHECK(rig.cp_read32(kCpDistance) == 0);
        CHECK(loads == 0);
        rig.send(Cmds{}.nop(0x20));
        CHECK(rig.cp_read32(kCpRptr) == 0x60420);
        CHECK(loads == 0);
        // Again with nothing written in between: it waits for the GX to be done. So does the status.
        go_on = true;
        CHECK(rig.cp_read32(kCpRptr) == 0x60420);
        CHECK(loads > 0);
        const int before = loads;
        CHECK((rig.status() & kReadIdle) != 0);
        CHECK(loads > before);
    }
    SUBCASE("a token without an interrupt") {
        rig.send(Cmds{}.bp(0x47, 0x1234).pad());
        rig.send(Cmds{}.nop(0x100));
        CHECK(in_time());
        go_on = true;
        CHECK(rig.gx.pe().read16(kPeToken) == 0x1234);  // this waits for what came before it
        CHECK(loads > 0);
    }
    SUBCASE("an interrupt comes when the GX gets there, with nothing but the guest running") {
        rig.pi.write32(kPiMask, 1u << Pi::kPeToken | 1u << Pi::kPeFinish);
        rig.gx.pe().write16(kPeCtrl, kTokenEnable | kFinishEnable);
        const auto cause = [&](unsigned bit) { return (rig.pi.cause() >> bit & 1) != 0; };
        rig.send(Cmds{}.bp(0x48, 0x4321).bp(0x45, 2).pad());
        rig.send(Cmds{}.nop(0x200));
        for (int i = 0; i < 1000; ++i) rig.gx.poll();
        CHECK_FALSE(cause(Pi::kPeToken));
        CHECK(in_time());
        go_on = true;
        SUBCASE("while it computes") {
            while (!cause(Pi::kPeFinish) && in_time()) rig.gx.poll();
        }
        SUBCASE("or at once, if that is all it waits for") { rig.gx.finish_reading(); }
        CHECK(cause(Pi::kPeToken));
        CHECK(cause(Pi::kPeFinish));
        CHECK(rig.gx.pe().read16(kPeToken) == 0x4321);
    }
    CHECK(in_time());
    go_on = true;
    rig.gx.stop_thread();
}

// Its interrupt found Luigi's Mansion half way through a command of its next picture, where the
// console's GX had long been done with so little.
TEST_CASE("a draw done never comes later than the console's GX could take") {
    GxRig rig;
    std::atomic<bool> slow{true};
    rig.gx.set_raw_sink({[](const gx::RawBatch&, bool) {}, [&] {
        if (slow.exchange(false)) std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }});
    std::uint64_t cycles = 1000;
    rig.gx.set_clock([&] { return cycles; });
    rig.gx.start_thread(rig.ram);
    rig.linked_fifo(0x60000, 0x67FE0);
    rig.pi.write32(kPiMask, 1u << Pi::kPeFinish);
    rig.gx.pe().write16(kPeCtrl, kTokenEnable | kFinishEnable);
    CHECK(rig.gx.cycles_until_owed(cycles) == ~std::uint64_t{0});
    rig.send(Cmds{}.nop(0x100).bp(0x45, 2).pad());
    const auto wait = rig.gx.cycles_until_owed(cycles);
    CHECK(wait >= 0x100);
    CHECK(wait < 100'000);
    const auto done = [&] { return (rig.pi.cause() >> Pi::kPeFinish & 1) != 0; };
    rig.gx.poll(cycles + wait - 1);
    CHECK_FALSE(done());
    rig.gx.poll(cycles + wait);
    CHECK(done());
    CHECK(rig.gx.cycles_until_owed(cycles) == ~std::uint64_t{0});
    rig.gx.stop_thread();
}

// Luigi's Mansion starts a draw done while the interrupt of the last one is still to come, and
// counts on both: with one for the two, it waited for ever.
TEST_CASE("the guest gets the interrupt of every token and draw done, however late it answers") {
    GxRig rig;
    rig.gx.start_thread(rig.ram);
    rig.linked_fifo(0x60000, 0x67FE0);
    rig.pi.write32(kPiMask, 1u << Pi::kPeToken | 1u << Pi::kPeFinish);
    rig.gx.pe().write16(kPeCtrl, kTokenEnable | kFinishEnable);
    const auto cause = [&](unsigned bit) { return (rig.pi.cause() >> bit & 1) != 0; };
    const auto start = std::chrono::steady_clock::now();
    const auto wait_for = [&](unsigned bit) {
        while (!cause(bit) && std::chrono::steady_clock::now() - start < std::chrono::seconds(4)) rig.gx.poll();
        return cause(bit);
    };
    for (int round = 0; round < 50; ++round) {
        for (std::uint32_t i = 1; i <= 3; ++i) {
            rig.send(Cmds{}.bp(0x48, i).bp(0x45, 2).pad());
            rig.send(Cmds{}.nop(0x200));
        }
        rig.send(Cmds{}.bp(0x47, 0x99).pad());
        // All of them can be there before the first answer, and its sync() finds the rest.
        if (round % 2) rig.gx.finish_reading();
        for (std::uint32_t i = 1; i <= 3; ++i) {
            CAPTURE(i);
            REQUIRE(wait_for(Pi::kPeToken));
            const auto token = rig.gx.pe().read16(kPeToken);
            CHECK((token == i || (i == 3 && token == 0x99)));
            rig.gx.pe().write16(kPeCtrl, kTokenEnable | kFinishEnable | kTokenAck);
            REQUIRE(wait_for(Pi::kPeFinish));
            rig.gx.pe().write16(kPeCtrl, kTokenEnable | kFinishEnable | kFinishAck);
        }
        rig.gx.finish_reading();
        CHECK(rig.gx.pe().read16(kPeToken) == 0x99);
        CHECK_FALSE(cause(Pi::kPeToken));
        CHECK_FALSE(cause(Pi::kPeFinish));
    }
    rig.gx.stop_thread();
}

TEST_CASE("the PI FIFO reset drops the gathered bytes and the CP's partial command") {
    GxRig rig;
    rig.pi.set_fifo_reset_sink([&] { rig.gx.reset_pipe(); });
    rig.linked_fifo(0x20000, 0x20FE0);
    rig.send(Cmds{}.nop(31).u8(0x61));  // a BP load's first byte ends the block
    rig.send(Cmds{}.junk(10));          // gathered, not sent
    rig.pi.write32(kPiFifoReset, 1);
    rig.send(Cmds{}.nop(32));
    CHECK(count(rig.gx, GxCommand::LoadBpReg) == 0);
    CHECK(count(rig.gx, GxCommand::Nop) == 63);
    CHECK(rig.gx.counters().fifo_bytes == 64);
    rig.pi.write32(kPiFifoReset, 0);  // bit 0 clear: nothing
    rig.send(Cmds{}.nop(16));
    rig.pi.write32(kPiFifoReset, 0);
    rig.send(Cmds{}.nop(16));
    CHECK(count(rig.gx, GxCommand::Nop) == 95);
}

TEST_CASE("the machine maps CP, PE and the pipe, and counts the FIFO per field") {
    DiscBuilder builder;
    const auto image = builder.write("gx_fifo");
    auto gc = GameCube::create(image);
    REQUIRE(gc != nullptr);
    auto& mem = gc->memory();
    constexpr std::uint32_t kCp = 0x0C000000, kPe = 0x0C001000, kPi = 0x0C003000;
    mem.write32(kPi + kPiFifoBase, 0x00100000);
    mem.write32(kPi + kPiFifoEnd, 0x00107FE0);
    mem.write32(kPi + kPiFifoWptr, 0x00100000);
    mem.write16(kCp + kCpBase, 0x0000);
    mem.write16(kCp + kCpBase + 2, 0x0010);
    mem.write16(kCp + kCpEnd, 0x7FE0);
    mem.write16(kCp + kCpEnd + 2, 0x0010);
    mem.write16(kCp + kCpWptr, 0x0000);
    mem.write16(kCp + kCpWptr + 2, 0x0010);
    mem.write16(kCp + kCpRptr, 0x0000);
    mem.write16(kCp + kCpRptr + 2, 0x0010);
    mem.write16(kCp + kCpHiMark, 0x4000);
    mem.write16(kCp + kCpCtrl, kGpRead | kGpLink);
    // A primitive with no attributes (0 bytes a vertex) and a token, as the CPU stores them.
    mem.write32(Memory::kPipeBase, 0x80000461);  // quads, 4 vertices; LOAD_BP_REG
    mem.write32(Memory::kPipeBase, 0x47000042);  // token 0x0042
    for (int i = 0; i < 6; ++i) mem.write32(Memory::kPipeBase, 0);
    CHECK(mem.read16(kPe + kPeToken) == 0x0042);
    CHECK(mem.mem1()[0x00100000] == 0x80);  // the FIFO in RAM holds the data
    CHECK(gc->gx().counters().fifo_bytes == 32);  // the field in progress
    CHECK(gc->stats().fifo_bytes_last_field == 0);
    // run_field ends as the next field starts: Stats shows the field that just finished.
    gc->run_field();
    Stats s = gc->stats();
    CHECK(s.fifo_bytes_last_field == 32);
    CHECK(s.gx_commands_last_field[static_cast<std::size_t>(GxCommand::LoadBpReg)] == 1);
    CHECK(s.gx_commands_last_field[static_cast<std::size_t>(GxCommand::Nop)] == 24);
    CHECK(s.gx_primitives_last_field == 1);
    CHECK(s.gx_vertices_last_field == 4);
    CHECK(gc->gx().counters().fifo_bytes == 0);
    // A field with no graphics data shows zeros.
    gc->run_field();
    s = gc->stats();
    CHECK(s.fifo_bytes_last_field == 0);
    CHECK(s.gx_primitives_last_field == 0);
    CHECK(s.gx_commands_last_field[static_cast<std::size_t>(GxCommand::Nop)] == 0);
    CHECK(mem.read16(kPe + kPeToken) == 0x0042);
}

TEST_CASE("the machine draws the FIFO's primitives through transform and assembly") {
    DiscBuilder builder;
    const auto image = builder.write("gx_draw");
    auto gc = GameCube::create(image);
    REQUIRE(gc != nullptr);
    // The HLE boot leaves the IPL's identity post matrix in rows 61-63 (Dolphin's EmulatedBS2).
    CHECK(gc->gx().state().post_matrix(61) == std::array<float, 12>{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
    auto& mem = gc->memory();
    constexpr std::uint32_t kCp = 0x0C000000, kPi = 0x0C003000;
    mem.write32(kPi + kPiFifoBase, 0x00100000);
    mem.write32(kPi + kPiFifoEnd, 0x00107FE0);
    mem.write32(kPi + kPiFifoWptr, 0x00100000);
    for (const std::uint32_t reg : {kCpBase, kCpWptr, kCpRptr}) {
        mem.write16(kCp + reg, 0x0000);
        mem.write16(kCp + reg + 2, 0x0010);
    }
    mem.write16(kCp + kCpEnd, 0x7FE0);
    mem.write16(kCp + kCpEnd + 2, 0x0010);
    mem.write16(kCp + kCpHiMark, 0x4000);
    mem.write16(kCp + kCpCtrl, kGpRead | kGpLink);
    const auto f = [](float v) { return std::bit_cast<std::uint32_t>(v); };
    // Position xyz f32 direct (VAT 0), identity matrix 0, the EFB viewport, orthographic
    // pass-through projection.
    Cmds setup;
    setup.cp(0x50, 1u << 9).cp(0x60, 0).cp(0x70, 1u | 4u << 1);
    setup.xf_values(0, {f(1), 0, 0, 0, 0, f(1), 0, 0, 0, 0, f(1), 0});
    setup.xf_values(0x101A, {f(320), f(-264), f(16777215), f(662), f(606), f(16777215)});
    setup.xf_values(0x1020, {f(1), 0, f(1), 0, f(1), 0, 1});
    const auto triangle = [](Cmds& c) {
        c.u8(0x90).u16(3);  // triangles, VAT 0
        c.f32(-0.5f).f32(-0.5f).f32(-0.5f).f32(0).f32(0.5f).f32(-0.5f).f32(0.5f).f32(-0.5f).f32(-0.5f);
    };
    triangle(setup);
    auto& profile = gc->backend().profile;
    CHECK(profile.run_cp.calls == 0);
    profile.enabled = true;
    gc->gx().write(setup.pad().b);
    CHECK(profile.run_cp.calls == setup.b.size() / 32);
    CHECK(profile.load_vertices.calls == 1);
    CHECK(profile.transform.calls == 1);
    CHECK(profile.assemble.calls == 1);
    CHECK(profile.draw_state.calls == 1);
    CHECK(profile.textures.calls == 1);
    CHECK(profile.draw.calls == 1);
    CHECK(profile.vertex_map.calls == 0);
    auto& backend = static_cast<gx::NullBackend&>(gc->backend());
    CHECK(backend.draws() == 1);
    CHECK(backend.triangles() == 1);
    // Cull all: nothing reaches the backend.
    Cmds culled;
    culled.bp(0x00, 3u << 14);
    triangle(culled);
    gc->gx().write(culled.pad().b);
    CHECK(profile.load_vertices.calls == 2);
    CHECK(profile.transform.calls == 1);
    CHECK(profile.draw.calls == 1);
    profile.enabled = false;
    CHECK(backend.draws() == 1);
    // A line is two triangles, whatever is culled.
    Cmds lines;
    lines.bp(0x00, 3u << 14).bp(0x22, 6).u8(0xA8).u16(2).f32(0).f32(0).f32(-0.5f).f32(1).f32(1).f32(-0.5f);
    gc->gx().write(lines.pad().b);
    CHECK(backend.draws() == 2);
    CHECK(backend.triangles() == 3);
}

TEST_CASE("a tolerant machine leaves out the draws it cannot do and goes on") {
    DiscBuilder builder;
    const auto image = builder.write("gx_tolerant");
    for (const bool threaded : {false, true}) {
        CAPTURE(threaded);
        auto gc = GameCube::create(image);
        REQUIRE(gc != nullptr);
        gc->set_threaded_gx(threaded);
        gc->set_tolerant(true);
        gc->memory().write16(0x0C000000 + kCpCtrl, kGpLink);  // the FIFO is only the pipe's
        auto& mem = gc->memory();
        for (const std::uint32_t reg : {kCpBase, kCpWptr, kCpRptr}) {
            mem.write16(0x0C000000 + reg, 0x0000);
            mem.write16(0x0C000000 + reg + 2, 0x0010);
        }
        mem.write16(0x0C000000 + kCpEnd, 0x7FE0);
        mem.write16(0x0C000000 + kCpEnd + 2, 0x0010);
        mem.write32(0x0C003000 + kPiFifoBase, 0x00100000);
        mem.write32(0x0C003000 + kPiFifoEnd, 0x00107FE0);
        mem.write32(0x0C003000 + kPiFifoWptr, 0x00100000);
        mem.write16(0x0C000000 + kCpCtrl, kGpRead | kGpLink);
        const auto f = [](float v) { return std::bit_cast<std::uint32_t>(v); };
        const auto triangle = [](Cmds& c, std::uint32_t opcode) {
            c.u8(opcode).u16(3);
            c.f32(-0.5f).f32(-0.5f).f32(-0.5f).f32(0).f32(0.5f).f32(-0.5f).f32(0.5f).f32(-0.5f).f32(-0.5f);
        };
        Cmds c;
        c.xf_values(0, {f(1), 0, 0, 0, 0, f(1), 0, 0, 0, 0, f(1), 0});
        c.xf_values(0x101A, {f(320), f(-264), f(16777215), f(662), f(606), f(16777215)});
        c.xf_values(0x1020, {f(1), 0, f(1), 0, f(1), 0, 1});
        c.cp(0x50, 1u << 9).cp(0x70, 1u | 4u << 1);
        c.bp(0x05, 0);              // no such register
        c.bp(0x00, 1u << 19);
        triangle(c, 0x90);          // z freeze
        c.bp(0x00, 0);
        triangle(c, 0x90);
        gc->gx().write(c.pad().b);
        gc->set_threaded_gx(false);
        CHECK(static_cast<gx::NullBackend&>(gc->backend()).triangles() == 1);
        CHECK(gc->omissions()->list().size() >= 2);
    }
}

TEST_CASE("the render queue preserves strip boundaries, drains across wraps and relays errors") {
    gx::NullBackend backend;
    backend.profile.enabled = true;
    gx::DrawQueue queue(backend);
    gx::State xf;
    const std::array<float, 6> viewport{320, -264, 16777215, 662, 606, 16777215};
    xf.load_xf(0x101A, std::bit_cast<std::array<std::uint32_t, 6>>(viewport));
    const auto strip = static_cast<std::uint8_t>(gx::Primitive::TriangleStrip);
    const std::array ranges{gx::PrimitiveRange{strip, 3}, gx::PrimitiveRange{strip, 3}};
    std::vector<gx::LoadedVertex> vertices;
    constexpr unsigned kDraws = 2 * gx::DrawQueue::kJobs + 1;
    std::uint64_t number = 0;
    for (unsigned i = 0; i < kDraws; ++i) {
        vertices.resize(6);
        queue.push(xf, {}, gx::CullMode::None, ranges, vertices);
        CHECK(vertices.empty());
        if (i >= gx::DrawQueue::kJobs) CHECK(vertices.capacity() >= 6);
        // Other work runs in its place between the draws.
        if (i == kDraws / 2) number = queue.push([&backend, i] { CHECK(backend.draws() == i + 1); });
    }
    CHECK(number == kDraws / 2 + 2);
    queue.wait(number);
    CHECK(backend.profile.drain.calls == 1);
    queue.drain();
    CHECK(backend.profile.enqueue.calls == kDraws);
    CHECK(backend.profile.transform.calls == kDraws);
    CHECK(backend.profile.assemble.calls == kDraws);
    CHECK(backend.profile.draw.calls == kDraws);
    CHECK(backend.profile.drain.calls == 2);
    CHECK(backend.draws() == kDraws);
    CHECK(backend.triangles() == 2 * kDraws);
    const std::array invalid{gx::PrimitiveRange{strip, 7}};
    vertices.resize(6);
    queue.push(xf, {}, gx::CullMode::None, invalid, vertices);
    CHECK_THROWS_AS(queue.drain(), gx::GxError);
    CHECK_THROWS_AS(queue.push(xf, {}, gx::CullMode::None, ranges, vertices), gx::GxError);
}

TEST_CASE("the render queue prepares each batch once, however full it gets") {
    struct Counter final : gx::Backend {
        std::size_t triangles = 0;
        void draw(const gx::DrawState&, std::span<const gx::ClipVertex>) override {}
        void draw_packed(const gx::DrawState&, std::span<const std::uint8_t>, std::span<const std::uint32_t> i) override {
            triangles += i.size() / 3;
        }
        void clear(gx::Rect, std::uint32_t, std::uint32_t, bool, bool, bool) override {}
        void read_color(gx::Rect, std::span<std::uint32_t>) override {}
        void read_depth(gx::Rect, std::span<std::uint32_t>) override {}
        gx::TextureHandle texture(const gx::TextureKey&, int, int, std::span<const std::uint32_t>) override { return {1}; }
    } backend;
    std::vector<std::uint8_t> mem1(64);
    Cmds triangle;
    triangle.u8(0x90).u16(3);
    for (const int v : {0, 0, 0, 0, 1, 0, 1, 0, 0}) triangle.u16(static_cast<std::uint32_t>(v));
    std::ranges::copy(triangle.b, mem1.begin());
    gx::State state;
    const std::array<float, 6> viewport{320, -264, 16777215, 662, 606, 16777215};
    state.load_xf(0x101A, std::bit_cast<std::array<std::uint32_t, 6>>(viewport));
    state.load_cp(0x50, 1u << 9);
    state.load_cp(0x70, 1u | 3u << 1);
    const gx::RawBatch batch{std::span(mem1).first(triangle.b.size()), 0, 6, 0};
    gx::DrawQueue queue(backend, mem1);
    std::size_t expected = 0;
    // Other work, done while the preparers sleep, then enough batches to go round the queue. A new
    // draw state each time keeps them apart.
    for (int round = 0; round < 400; ++round) {
        for (int i = 0; i < 40 + round % 90; ++i) queue.push([] {});
        for (std::size_t i = 0; i < gx::DrawQueue::kJobs + 8; ++i) {
            queue.push(state, std::make_shared<const gx::DrawState>(), gx::CullMode::None, batch, true);
            ++expected;
        }
        queue.wait_loaded();  // forever, if one was counted twice
        if (round % 8 == 0) queue.drain();
    }
    queue.drain();
    CHECK(backend.triangles == expected);
}

TEST_CASE("the render queue joins batches only while nothing but their vertices changes") {
    struct Recorder final : gx::Backend {
        std::vector<std::pair<float, std::size_t>> draws;  // the viewport's x, triangles
        void draw(const gx::DrawState&, std::span<const gx::ClipVertex>) override {}
        void clear(gx::Rect, std::uint32_t, std::uint32_t, bool, bool, bool) override {}
        void read_color(gx::Rect, std::span<std::uint32_t>) override {}
        void read_depth(gx::Rect, std::span<std::uint32_t>) override {}
        gx::TextureHandle texture(const gx::TextureKey&, int, int, std::span<const std::uint32_t>) override { return {1}; }
        void draw_packed(const gx::DrawState& state, std::span<const std::uint8_t>, std::span<const std::uint32_t> i) override {
            draws.emplace_back(state.viewport.x, i.size() / 3);
        }
    } backend;
    // Ten triangle commands of 16-bit positions, one after another in MEM1.
    std::vector<std::uint8_t> mem1(4096);
    Cmds commands;
    for (int i = 0; i < 10; ++i) {
        commands.u8(0x90).u16(3);
        for (const int v : {0, 0, 0, 0, 1, 0, 1, 0, 0}) commands.u16(static_cast<std::uint32_t>(v));
    }
    std::ranges::copy(commands.b, mem1.begin());
    constexpr std::size_t kBytes = 3 + 3 * 6;
    gx::State state;
    const std::array<float, 6> viewport{320, -264, 16777215, 662, 606, 16777215};
    state.load_xf(0x101A, std::bit_cast<std::array<std::uint32_t, 6>>(viewport));
    state.load_cp(0x50, 1u << 9);
    state.load_cp(0x70, 1u | 3u << 1);
    const auto draw = [](float x) {
        gx::DrawState d;
        d.viewport.x = x;
        return std::make_shared<const gx::DrawState>(d);
    };
    const auto first = draw(1), second = draw(2);
    std::size_t next = 0;
    gx::DrawQueue queue(backend, mem1);
    const auto push = [&](const auto& d) {
        queue.push(state, d, gx::CullMode::None, {std::span(mem1).subspan(kBytes * next++, kBytes), 0, 6, 0}, true);
    };
    for (int i = 0; i < 3; ++i) push(first);
    push(second);
    const auto version = state.version();
    state.load_cp(0x70, 1u | 3u << 1);  // the same value: no change
    CHECK(state.version() == version);
    push(second);
    state.load_xf(0x0000, std::array{std::bit_cast<std::uint32_t>(2.0f)});
    CHECK(state.version() != version);
    push(second);
    queue.drain();
    // However many were joined, each state's triangles are there, in order.
    std::vector<std::pair<float, std::size_t>> total;
    for (const auto& [x, n] : backend.draws) {
        if (total.empty() || total.back().first != x) total.emplace_back(x, 0);
        total.back().second += n;
    }
    CHECK(total == std::vector<std::pair<float, std::size_t>>{{1.0f, 3}, {2.0f, 3}});
}

TEST_CASE("a machine with graphics threads draws the same triangles and answers the guest the same") {
    struct Recorder final : gx::Backend {
        std::vector<std::vector<gx::ClipVertex>> draws;
        void draw(const gx::DrawState&, std::span<const gx::ClipVertex> t) override { draws.emplace_back(t.begin(), t.end()); }
        void clear(gx::Rect, std::uint32_t, std::uint32_t, bool, bool, bool) override {}
        void read_color(gx::Rect, std::span<std::uint32_t> p) override { std::ranges::fill(p, 0u); }
        void read_depth(gx::Rect, std::span<std::uint32_t> p) override { std::ranges::fill(p, 0u); }
        gx::TextureHandle texture(const gx::TextureKey&, int, int, std::span<const std::uint32_t>) override { return {1}; }
    };
    DiscBuilder builder;
    const auto image = builder.write("gx_threads");
    struct Machine {
        Recorder* backend;
        std::unique_ptr<GameCube> gc;
    };
    const auto make = [&](bool threaded) {
        auto backend = std::make_unique<Recorder>();
        auto* raw = backend.get();
        auto gc = GameCube::create(image, std::move(backend));
        REQUIRE(gc != nullptr);
        auto& mem = gc->memory();
        constexpr std::uint32_t kCp = 0x0C000000, kPi = 0x0C003000;
        mem.write32(kPi + kPiFifoBase, 0x00100000);
        mem.write32(kPi + kPiFifoEnd, 0x00107FE0);
        mem.write32(kPi + kPiFifoWptr, 0x00100000);
        for (const std::uint32_t reg : {kCpBase, kCpWptr, kCpRptr}) {
            mem.write16(kCp + reg, 0x0000);
            mem.write16(kCp + reg + 2, 0x0010);
        }
        mem.write16(kCp + kCpEnd, 0x7FE0);
        mem.write16(kCp + kCpEnd + 2, 0x0010);
        mem.write16(kCp + kCpHiMark, 0x4000);
        mem.write16(kCp + kCpCtrl, kGpRead | kGpLink);
        gc->set_threaded_gx(threaded);
        return Machine{raw, std::move(gc)};
    };
    auto plain = make(false), threaded = make(true);
    std::uint32_t seed = 1;
    const auto random = [&](std::uint32_t n) { return (seed = seed * 1664525 + 1013904223) / 65536 % n; };
    const auto f = [](float v) { return std::bit_cast<std::uint32_t>(v); };
    Cmds setup;
    setup.xf_values(0, {f(1), 0, 0, 0, 0, f(1), 0, 0, 0, 0, f(1), 0});
    setup.xf_values(0x400, {f(1), 0, 0, 0, f(1), 0, 0, 0, f(1)});
    setup.xf_values(0x101A, {f(320), f(-264), f(16777215), f(662), f(606), f(16777215)});
    setup.xf_values(0x1020, {f(1), 0, f(1), 0, f(1), 0, 1});
    // One lit channel, so the normals matter, also the remembered one.
    setup.xf_values(0x1009, {1, 0, 0, 0xFFFFFFFF}).xf_values(0x100E, {1u << 1 | 1u << 2 | 2u << 7});
    setup.xf_values(0x603, {0xFF804000}).xf_values(0x60A, {f(1), f(2), f(4)});
    setup.cp(0x70, 1u | 4u << 1 | 4u << 10).cp(0xA0, 0x200000).cp(0xB0, 12).cp(0xA1, 0x210000).cp(0xB1, 12);
    for (auto* m : {&plain, &threaded}) m->gc->gx().write(Cmds(setup).pad().b);
    for (int round = 0; round < 60; ++round) {
        // The arrays change as soon as the GX says it is done with the previous ones.
        for (std::uint32_t at = 0; at < 0x20000; at += 4) {
            const auto value = f(static_cast<float>(random(2001)) / 1000.0f - 1.0f);
            if (at % 0x10000 < 0x1000)
                for (auto* m : {&plain, &threaded}) m->gc->memory().write32(0x200000 + at, value);
        }
        Cmds list, commands;
        const auto primitives = [&](Cmds& to, bool normals) {
            for (auto n = 1 + random(12); n > 0; --n) {
                const auto count = 3 + random(20);
                to.u8(std::array{0x90u, 0x98u, 0xA0u, 0x80u}[random(4)]).u16(count);
                for (std::uint32_t i = 0; i < count; ++i) {
                    to.u16(random(12) ? random(300) : 0xFFFF);
                    if (normals) to.u16(random(300));
                }
            }
        };
        for (int part = 0; part < 6; ++part) {
            // What the guest can see, both in the FIFO and in a list, anywhere in a burst.
            for (auto* to : {&commands, &list}) {
                to->nop(static_cast<int>(random(32)));
                if (random(3) == 0) to->bp(random(2) ? 0x47 : 0x48, random(0x10000));
                if (random(4) == 0) to->bp(0x45, 2);
            }
            const bool normals = random(3) != 0;
            const auto cull = random(4) << 14;
            for (auto* to : {&commands, &list}) {
                to->bp(0x00, cull).cp(0x50, 3u << 9 | (normals ? 3u << 11 : 0u));
                primitives(*to, normals);
            }
        }
        list.pad();
        for (std::uint32_t i = 0; i < list.b.size(); ++i)
            for (auto* m : {&plain, &threaded}) m->gc->memory().write8(0x230000 + i, list.b[i]);
        commands.call_dl(0x230000, static_cast<std::uint32_t>(list.b.size())).bp(0x45, 2).pad();
        constexpr std::uint32_t kPe = 0x0C001000, kPiCause = 0x0C003000;
        std::array<std::uint32_t, 2> seen{};
        for (auto* m : {&plain, &threaded}) {
            auto& bus = m->gc->memory();
            // Through the bus, as the Gekko.
            for (std::size_t i = 0; i < commands.b.size(); i += 4)
                bus.write32(Memory::kPipeBase, std::uint32_t{commands.b[i]} << 24 | std::uint32_t{commands.b[i + 1]} << 16 |
                                                   std::uint32_t{commands.b[i + 2]} << 8 | commands.b[i + 3]);
            auto& s = seen[m == &threaded];
            (void)m->gc->gx();  // waits for the thread; the first interrupts have come by then
            constexpr std::uint32_t kBoth = 1u << Pi::kPeToken | 1u << Pi::kPeFinish;
            s = bus.read32(kPiCause);
            // The thread can have more of them to give, one for each answer.
            for (int i = 0; i < 100 && (bus.read32(kPiCause) & kBoth); ++i)
                bus.write16(kPe + kPeCtrl, kTokenEnable | kFinishEnable | kTokenAck | kFinishAck);
            CHECK((bus.read32(kPiCause) & kBoth) == 0);
            s ^= std::uint32_t{bus.read16(kPe + kPeToken)} << 16;
        }
        REQUIRE(seen[0] == seen[1]);
    }
    CHECK(threaded.gc->gx().counters().vertices == plain.gc->gx().counters().vertices);
    CHECK(threaded.gc->gx().counters().primitives == plain.gc->gx().counters().primitives);
    threaded.gc->set_threaded_gx(false);  // waits for all of it
    CHECK(threaded.gc->gx().state().last_normal() == plain.gc->gx().state().last_normal());
    // The queue may join batches, but not reorder them.
    CHECK(plain.backend->draws.size() > 200);
    CHECK(threaded.backend->draws.size() <= plain.backend->draws.size());
    const auto all = [](const Recorder& recorder) {
        std::vector<gx::ClipVertex> triangles;
        for (const auto& draw : recorder.draws) triangles.insert(triangles.end(), draw.begin(), draw.end());
        return triangles;
    };
    const auto a = all(*plain.backend), b = all(*threaded.backend);
    REQUIRE(a.size() == b.size());
    REQUIRE(std::memcmp(a.data(), b.data(), a.size() * sizeof(a[0])) == 0);

    // An index outside MEM1 stops the machine by the time the GX says it is done.
    threaded.gc->set_threaded_gx(true);
    const auto broken = Cmds{}.bp(0x00, 0).cp(0x50, 3u << 9).cp(0xA0, 0x017FFFF0).u8(0x90).u16(3).u16(0).u16(9).u16(9).bp(0x45, 2).pad();
    const auto until_done = [&] {
        threaded.gc->gx().write(broken.b);
        (void)threaded.gc->memory().read16(0x0C001000 + kPeCtrl);
    };
    CHECK_THROWS_AS(until_done(), gx::GxError);
}

TEST_CASE("display lists batch adjacent primitives without joining strips or crossing state writes") {
    GxRig rig;
    rig.linked_fifo(0x20000, 0x20FE0);
    std::vector<std::size_t> sizes;
    rig.gx.set_batch_sink([&](auto ranges, const auto& vertices) {
        sizes.push_back(ranges.size());
        CHECK(vertices.size() == ranges.size() * 3);
        for (const auto& range : ranges) CHECK(range.count == 3);
    });
    Cmds list;
    list.u8(0x98).u16(3).u8(0x98).u16(3).bp(0x00, 0).u8(0x90).u16(3).u8(0x91).u16(3).pad();
    rig.put(0x30000, list);
    rig.send(Cmds{}.call_dl(0x30000, 32).pad());
    CHECK(sizes == std::vector<std::size_t>{2, 1, 1});
    CHECK(rig.gx.counters().primitives == 4);
    CHECK(rig.gx.counters().vertices == 12);
}

TEST_CASE("the FIFO hands primitives to the draw sink") {
    GxRig rig;
    rig.linked_fifo(0x20000, 0x20FE0);
    struct Draw {
        std::uint8_t primitive, vat;
        std::vector<gx::LoadedVertex> vertices;
    };
    std::vector<Draw> draws;
    std::vector<std::uint32_t> bps;
    rig.gx.set_draw_sink([&](std::uint8_t primitive, std::uint8_t vat, std::vector<gx::LoadedVertex>&& v) {
        draws.push_back({primitive, vat, std::move(v)});
    });
    rig.gx.set_bp_sink([&](std::uint32_t word) { bps.push_back(word); });

    // Position xy u8 (fraction 1) and an RGBA8 color in VAT group 2: 6 bytes a vertex.
    Cmds cmds;
    cmds.cp(0x50, 1u << 9 | 1u << 13).cp(0x60, 0).cp(0x72, 1u << 4 | 5u << 14);
    cmds.u8(0x92).u16(3);  // triangles, VAT 2
    for (std::uint32_t i = 0; i < 3; ++i) cmds.u8(2 * i).u8(4).u8(0x10 + i).u8(0x20).u8(0x30).u8(0x40);
    cmds.bp(0x40, 0x17).bp(0x47, 0x1234).bp(0x45, 0x02).pad();
    rig.send(cmds);
    REQUIRE(draws.size() == 1);
    CHECK(draws[0].primitive == 2);  // GX_DRAW_TRIANGLES: opcode bits 3-6
    CHECK(draws[0].vat == 2);
    REQUIRE(draws[0].vertices.size() == 3);
    CHECK(draws[0].vertices[2].pos[0] == 2.0f);
    CHECK(draws[0].vertices[2].pos[1] == 2.0f);
    CHECK(draws[0].vertices[2].color[0] == 0x40302012u);
    CHECK(draws[0].vertices[2].color_count == 1);
    // The counters and the PE are as without a sink.
    CHECK(rig.gx.counters().primitives == 1);
    CHECK(rig.gx.counters().vertices == 3);
    CHECK(rig.gx.pe().read16(kPeToken) == 0x1234);
    // Only BP registers with side effects reach the BP sink, with their stored value.
    CHECK(bps == std::vector<std::uint32_t>{0x47001234u, 0x45000002u});

    // A display list's primitives (a strip, VAT 2) and an EFB copy.
    Cmds list;
    list.u8(0x9A).u16(1).u8(6).u8(8).u8(1).u8(2).u8(3).u8(4).pad();
    rig.put(0x30000, list);
    rig.send(Cmds{}.call_dl(0x30000, 32).bp(0x52, 0).pad());
    REQUIRE(draws.size() == 2);
    CHECK(draws[1].primitive == 3);  // GX_DRAW_TRIANGLE_STRIP
    CHECK(draws[1].vertices[0].pos[0] == 3.0f);
    CHECK(bps.back() == 0x52000000u);

    // A loader error stops at the primitive: an indexed position outside MEM1.
    rig.send(Cmds{}.cp(0x50, 2u << 9).cp(0x72, 0).cp(0xA0, 0x017FFFFF).pad());
    CHECK_THROWS_AS(rig.send(Cmds{}.u8(0x92).u16(1).u8(0).pad()), gx::GxError);
}

TEST_CASE("a lit FIFO draw without normals uses the last raw normal from a previous draw") {
    GxRig rig;
    rig.linked_fifo(0x20000, 0x20FE0);
    std::vector<gx::ClipVertex> lit;
    rig.gx.set_draw_sink([&](std::uint8_t, std::uint8_t, std::vector<gx::LoadedVertex>&& vertices) {
        if (!vertices.empty() && !vertices.front().has_normal) lit = gx::transform(rig.gx.state(), vertices);
    });

    // Direct u8 XY positions and float XYZ normals. The last decoded normal is -Z.
    Cmds load_normals;
    load_normals.cp(0x50, 1u << 9 | 1u << 11).cp(0x70, 4u << 10);
    load_normals.u8(0xB8).u16(2).u16(0).f32(0).f32(0).f32(1).u16(0).f32(0).f32(0).f32(-1);
    rig.send(load_normals.pad());
    REQUIRE(rig.gx.counters().primitives == 1);

    // Normals now absent. The current matrix flips Z so the remembered -Z faces the red light.
    constexpr std::uint32_t kOne = std::bit_cast<std::uint32_t>(1.0f);
    constexpr std::uint32_t kMinusOne = std::bit_cast<std::uint32_t>(-1.0f);
    Cmds light_vertex;
    light_vertex.cp(0x50, 1u << 9)
        .xf_values(0x400, {kOne, 0, 0, 0, kOne, 0, 0, 0, kMinusOne})
        .xf_values(0x1009, {1, 0, 0, 0xFFFFFFFF})
        .xf_values(0x100E, {1u << 1 | 1u << 2 | 2u << 7})
        .xf_values(0x603, {0xFF000000})
        .xf_values(0x60A, {0, 0, std::bit_cast<std::uint32_t>(4.0f)})
        .u8(0xB8).u16(1).u16(0);
    rig.send(light_vertex.pad());
    REQUIRE(lit.size() == 1);
    CHECK(lit[0].color[0][0] == 1.0f);
    CHECK(lit[0].color[0][1] == 0.0f);
    CHECK(lit[0].color[0][2] == 0.0f);
}

TEST_CASE("an unmodelled GX register through the FIFO stops naming it and the command's address") {
    GxRig rig;
    rig.linked_fifo(0x20000, 0x20FE0);
    try {
        rig.send(Cmds{}.nop(3).bp(0x4C, 0).pad());
        FAIL("no error");
    } catch (const gx::GxError& e) {
        CHECK(e.word_or_address == 0x4C);
        CHECK(std::string(e.what()).find("0x00020003") != std::string::npos);
    }
    GxRig rig2;
    rig2.linked_fifo(0x20000, 0x20FE0);
    try {
        rig2.send(Cmds{}.xf(0x1013, 1).pad());
        FAIL("no error");
    } catch (const gx::GxError& e) {
        CHECK(e.word_or_address == 0x1013);
    }
}
