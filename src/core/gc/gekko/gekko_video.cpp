#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <utility>

#include "gc/gekko/gekko_jit.hpp"
#include "gc/gekko/gekko_ops.hpp"
#include "gc/memory.hpp"

// What GekkoJit runs instead of the video library's code (thp.hpp), with the registers and the memory
// it would have: the same results in memory, and the time it takes. The registers that the callers do
// not look at afterwards keep what they had.
namespace ezy::gc {
namespace {

std::uint32_t get(const std::uint8_t* p) { return std::uint32_t{p[0]} << 24 | std::uint32_t{p[1]} << 16 | std::uint32_t{p[2]} << 8 | p[3]; }
std::uint16_t get16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] << 8 | p[1]); }
void put16(std::uint8_t* p, std::uint32_t v) { p[0] = static_cast<std::uint8_t>(v >> 8), p[1] = static_cast<std::uint8_t>(v); }
void put(std::uint8_t* p, std::uint32_t v) { put16(p, v >> 16), put16(p + 2, v); }

// What the library knows of a video.
constexpr std::uint32_t kTableOf = 1664, kBaseOf = 1668, kNext = 6;  // for each component
constexpr std::uint32_t kRow = 1686, kPosition = 1692, kRestarts = 1705, kToRestart = 1708, kInfoEnd = 1710;
constexpr std::uint32_t kTypes = 7;
constexpr std::uint32_t kMostInAStretch = 4096;  // bytes of the stream that are read between two events

struct Guest {
    jit::Context* ctx;
    Gekko& cpu;
    std::uint32_t ram_size;  // what the cached addresses reach

    static constexpr std::uint32_t kBase = 0x80000000u;
    const GekkoState& state() const { return cpu.state(); }
    std::uint32_t r(unsigned i) const { return state().gpr[i]; }

    // Host memory of a range, in RAM or the locked cache, or nullptr.
    std::uint8_t* find(std::uint32_t ea, std::uint32_t bytes, bool store = false) const {
        return std::uint64_t{ea - kBase} + bytes <= ram_size ? ctx->ram + (ea - kBase) : elsewhere(ea, bytes, store);
    }
    std::uint8_t* elsewhere(std::uint32_t ea, std::uint32_t bytes, bool store) const {
        const auto line = ea - Memory::kLockedCacheBase;
        if (ctx->scratchpad && std::uint64_t{line} + bytes <= Memory::kLockedCacheSize) return ctx->scratchpad + line;
        const auto at = cpu.try_data_address(ea, store), last = cpu.try_data_address(ea + bytes - 1, store);
        return at && last && *last - *at == bytes - 1 && is_ram(*at, bytes, ctx->ram_size) ? ctx->ram + *at : nullptr;
    }
    // To write there: not where there is code.
    std::uint8_t* claim(std::uint32_t ea, std::uint32_t bytes) const {
        auto* const to = find(ea, bytes, true);
        const auto& writes = cpu.bus().mem1_writes();
        if (!to || (ctx->scratchpad && to >= ctx->scratchpad && to < ctx->scratchpad + Memory::kLockedCacheSize)) return to;
        if (!writes.code_lines) return nullptr;
        const auto at = static_cast<std::size_t>(to - ctx->ram), last = at + bytes - 1;
        for (auto line = at >> Mem1Writes::line_shift; line <= last >> Mem1Writes::line_shift; ++line)
            if (writes.code_lines[line]) return nullptr;
        for (auto page = at >> Mem1Writes::shift; page <= last >> Mem1Writes::shift; ++page) ++writes.generations[page];
        return to;
    }
    const std::uint8_t* near13(const thp::Function& f) const { return find(r(13) + static_cast<std::uint32_t>(f.near13.start), f.near13.bytes); }
};

// What one of the transforms needs besides its block.
struct Pixels {
    thp::Constants constants{};
    float in_scale = 0, out_scale = 0;
    std::uint8_t* middle = nullptr;
    bool good = false;

    Pixels(const Guest& guest, const thp::Function& function) {
        const auto& state = guest.state();
        const auto& gqr = state.gqr;
        if ((state.fpscr & Gekko::kFpscrRn) || ((gqr[0] | gqr[0] >> 16) & kTypes) || (gqr[5] >> 16 & kTypes) != 7 || (gqr[6] & kTypes) != 4)
            return;  // not rounding to nearest, or not floats, from signed 16 bits and to bytes
        const auto* numbers = guest.find(guest.r(2) + static_cast<std::uint32_t>(function.near2.start), function.near2.bytes);
        middle = guest.claim(function.table, 256);
        if (!numbers || !middle) return;
        // It reads them from f29 to f25.
        for (std::size_t i = 0; i < constants.size(); ++i) constants[constants.size() - 1 - i] = std::bit_cast<float>(get(numbers + function.variables[i]));
        const auto scale = [](std::uint32_t format, int sign) {
            return std::bit_cast<float>(static_cast<std::uint32_t>(127 + sign * (static_cast<int>(format << 18) >> 26)) << 23);
        };
        in_scale = scale(gqr[5] >> 16, -1), out_scale = scale(gqr[6], 1);
        good = true;
    }
    unsigned draw(thp::Which which, const std::uint8_t* in, const thp::Factors& factors, std::uint8_t* to, std::uint32_t width) const {
        // Tiles of 8x4 pixels.
        if (which == thp::Which::LowerTransform) to += 8 * width;
        return thp::transform(which, in, factors, middle, to, to + 4 * width, constants, in_scale, out_scale);
    }
};

}  // namespace

// The tables with the codes of a component, as they are now, or nullptr.
const thp::Codebook* GekkoJit::Video::codes_of(const std::uint8_t* const (&tables)[2], const std::uint8_t* const (&values)[2], std::size_t component) {
    auto* books = &codes[2 * component];
    for (std::size_t i = 0; i < 2; ++i)
        if (!tables[i] || !values[i] || !books[i].load(tables[i], values[i])) return nullptr;
    return books;
}

namespace {
// Where the codes of a function that reads blocks are.
struct Codes {
    const std::uint8_t* tables[2]{};
    const std::uint8_t* values[2]{};
    const std::uint8_t* zigzag = nullptr;
    Codes(const Guest& guest, const thp::Function& function) {
        const auto* variables = guest.near13(function);
        for (std::size_t i = 0; variables && i < 2; ++i) {
            tables[i] = guest.find(get(variables + function.variables[i]), thp::Codebook::kTableBytes);
            if (tables[i]) values[i] = guest.find(get(tables[i] + thp::Codebook::kValuesAt), thp::Codebook::kValues);
        }
        zigzag = guest.find(function.table, thp::kZigzagBytes);
    }
};
std::size_t component_of(thp::Which which) { return static_cast<std::size_t>(which) - static_cast<std::size_t>(thp::Which::Luminance); }
bool can_zero(const Guest& guest, std::uint32_t ea) { return (ea & 31) == 0 && (guest.state().hid0 & Gekko::kHid0Dce); }  // with dcbz
}  // namespace

namespace {
// Whether what was found in the `bytes` from `at` on is still there. Only the first instructions are
// in the block that calls this, so the others may have changed without anybody dropping it.
template <class Look>
bool still_there(const Mem1Writes& writes, std::uint32_t at, std::uint32_t bytes, std::uint64_t& written, Look look) {
    const auto now = writes.sum(at, bytes) + 1;  // 0: never looked at
    if (now == written) return true;
    if (!look()) return false;
    written = now;
    return true;
}
}  // namespace

// Gives 0 if this is not the usual case, or an event is due before its end: then the game's own code
// does it. What may be written by then, it writes again.
std::uint64_t GekkoJit::video_function(jit::Context* ctx, std::uint64_t ram_size, std::uint64_t index, std::uint64_t) noexcept {
    auto& chain = *reinterpret_cast<Chain*>(ctx);
    auto& video = chain.owner->video_;
    auto& [function, written] = video.functions[index];
    const Guest guest{ctx, *static_cast<Gekko*>(ctx->user), static_cast<std::uint32_t>(ram_size)};
    if (!still_there(guest.cpu.bus().mem1_writes(), function.at, function.bytes, written,
                     [&] { return thp::function_at({ctx->ram, ctx->ram_size}, function.at) == function; }))
        return 0;
    const auto left = chain.left - static_cast<std::int32_t>(kBlockWords);
    unsigned count = 0;
    if (function.which == thp::Which::Transform || function.which == thp::Which::LowerTransform) {
        if (left < static_cast<std::int32_t>(thp::kMostInTransform)) return 0;
        const Pixels pixels(guest, function);
        const auto* variables = guest.near13(function);
        if (!pixels.good || !variables) return 0;
        const auto table = get(variables + function.variables[5]), width = get(variables + function.variables[6]), picture = get(variables + function.variables[7]);
        const auto* in = guest.find(guest.r(3), thp::kBlockBytes);
        const auto* factors = guest.find(table, thp::Factors::kBytes);
        auto* to = width <= 4096 ? guest.claim(picture + 4 * guest.r(4), (function.which == thp::Which::LowerTransform ? 12 : 4) * width + 32) : nullptr;
        if (!in || !factors || !to) return 0;
        auto& prepared = video.factors[table / thp::Factors::kBytes % video.factors.size()];  // the tables of a picture follow each other
        if (!prepared.load(factors)) return 0;
        count = pixels.draw(function.which, in, prepared, to, width);
        if (!count) return 0;
    } else {
        const auto component = component_of(function.which);
        auto* info = guest.claim(guest.r(3) + kTableOf, kInfoEnd - kTableOf);
        auto* out = can_zero(guest, guest.r(4)) ? guest.claim(guest.r(4), thp::kBlockBytes) : nullptr;
        if (!info || !out) return 0;
        info -= kTableOf;
        auto* const base = info + kBaseOf + kNext * component;
        thp::Stream stream{.word = get(info + kPosition + 4), .bit = get(info + kPosition + 8), .at = get(info + kPosition), .base = get16(base)};
        const auto* bytes = (stream.at & 3) ? nullptr : guest.find(stream.at, thp::kMostStream);
        const Codes codes(guest, function);
        const auto* books = video.codes_of(codes.tables, codes.values, component);
        if (!bytes || !books || !codes.zigzag) return 0;
        count = thp::read_block(function.which, stream, bytes, books[0], books[1], codes.zigzag, out);
        if (!count || static_cast<std::int32_t>(count) > left) return 0;
        put(info + kPosition, stream.at), put(info + kPosition + 4, stream.word), put(info + kPosition + 8, stream.bit);
        put16(base, stream.base);
    }
    chain.left -= static_cast<std::int32_t>(count) - 1;  // the exit counts the other one
    return 1;
}

// From one of the steps of a macroblock on, as many as there is time for before the next event, up to
// the end of the last macroblock. Gives 0 if there is none, and then the game's own code does the next.
std::uint64_t GekkoJit::video_loop(jit::Context* ctx, std::uint64_t ram_size, std::uint64_t index, std::uint64_t step) noexcept {
    constexpr std::uint32_t kBlocks = 6, kSide = 16, kComponents = 3;
    constexpr auto kAll = thp::kSteps.size();
    auto& chain = *reinterpret_cast<Chain*>(ctx);
    auto& video = chain.owner->video_;
    auto& [loop, written] = video.loops[index];
    const Guest guest{ctx, *static_cast<Gekko*>(ctx->user), static_cast<std::uint32_t>(ram_size)};
    auto& state = guest.cpu.state();
    auto& r = state.gpr;
    const auto left = chain.left - static_cast<std::int32_t>(kBlockWords);
    if (left < static_cast<std::int32_t>(thp::kMostInTransform)) return 0;
    // The library is together: from the first of its parts to the last one.
    const auto parts = {std::pair{loop.body, 4 * loop.words}, {loop.luminance.at, loop.luminance.bytes}, {loop.blue.at, loop.blue.bytes},
                        {loop.red.at, loop.red.bytes}, {loop.upper.at, loop.upper.bytes}, {loop.lower.at, loop.lower.bytes}};
    std::uint32_t begin = ~0u, end = 0;
    for (const auto& [at, bytes] : parts) begin = std::min(begin, at), end = std::max(end, at + bytes);
    if (!still_there(guest.cpu.bus().mem1_writes(), begin, end - begin, written, [&] {
            std::size_t same_step = 0;
            return thp::loop_at({ctx->ram, ctx->ram_size}, loop.body, same_step) == loop;
        }))
        return 0;

    auto* const own = guest.claim(r[13] + static_cast<std::uint32_t>(loop.variables.near13.start), loop.variables.near13.bytes);
    if (!own) return 0;
    const auto& where = loop.variables.variables;
    const auto video_at = get(own + where[0]), width = r[loop.width], half = r[loop.half];
    auto* info = guest.claim(video_at + kTableOf, kInfoEnd - kTableOf);
    const auto* coefficients = guest.find(r[loop.coefficients], 4 * kBlocks);
    const auto* pictures = guest.find(r[loop.pictures], 4 * kComponents);
    if (!info || !coefficients || !pictures || width > 4096 || half != width / 2) return 0;
    info -= kTableOf;
    auto number = r[loop.number];
    const std::uint32_t row = get16(info + kRow);
    if (number >= row || row * kSide > width || row > 255) return 0;

    std::array<std::uint8_t*, kBlocks> blocks;
    for (std::uint32_t i = 0; i < kBlocks; ++i) {
        const auto at = get(coefficients + 4 * i);
        blocks[i] = can_zero(guest, at) ? guest.claim(at, thp::kBlockBytes) : nullptr;
        if (!blocks[i]) return 0;
    }
    const Pixels upper(guest, loop.upper), lower(guest, loop.lower);
    if (!upper.good || !lower.good) return 0;
    const std::array<const thp::Function*, kComponents> readers{&loop.luminance, &loop.blue, &loop.red};
    std::array<const thp::Codebook*, kComponents> books;
    std::array<std::uint32_t, kComponents> tables, picture_at;
    std::array<std::uint8_t*, kComponents> picture;
    std::array<const std::uint8_t*, kComponents> zigzag;
    std::array<std::uint16_t, kComponents> bases;
    for (std::uint32_t i = 0; i < kComponents; ++i) {
        const Codes codes(guest, *readers[i]);
        books[i] = video.codes_of(codes.tables, codes.values, i);
        zigzag[i] = codes.zigzag;
        tables[i] = video_at + info[kTableOf + kNext * i] * thp::Factors::kBytes;
        const auto* factors = guest.find(tables[i], thp::Factors::kBytes);
        picture_at[i] = get(pictures + 4 * i);
        picture[i] = guest.claim(picture_at[i], i ? 8 * half : kSide * width);
        if (!books[i] || !zigzag[i] || !factors || !video.factors[i].load(factors) || !picture[i]) return 0;
        bases[i] = get16(info + kBaseOf + kNext * i);
    }
    thp::Stream stream{.word = get(info + kPosition + 4), .bit = get(info + kPosition + 8), .at = get(info + kPosition)};
    const auto stream_at = stream.at;
    const auto* bytes = (stream_at & 3) ? nullptr : guest.find(stream_at, kMostInAStretch);
    if (!bytes) return 0;
    const bool restarts = info[kRestarts] != 0;
    std::uint32_t to_restart = get16(info + kToRestart);

    std::int32_t total = 0;
    std::uint32_t drawn = kComponents;  // of which one the last pixels were
    const auto component_of_block = [](std::size_t block) { return block < 4 ? std::size_t{0} : block - 3; };
    bool any = false, ended = false;
    for (;;) {
        if (step == kAll) {
            if (restarts && to_restart == 1) break;  // what it does then is left for the game
            const auto rest = static_cast<std::int32_t>(thp::kLoopBody - thp::start_of(kAll) + (restarts ? loop.counting : 0));
            if (total + rest + static_cast<std::int32_t>(thp::kLoopEnd) > left) break;
            total += rest;
            if (restarts) --to_restart;
            any = true;
            if (number + 1 == row) {
                ended = true;  // the loop's own end comes next
                break;
            }
            total += static_cast<std::int32_t>(thp::kLoopEnd);
            ++number;
            step = 0;
        }
        const auto block = step % kBlocks;
        const auto component = component_of_block(block);
        auto count = static_cast<std::int32_t>(thp::start_of(step + 1) - thp::start_of(step));
        unsigned one;
        if (step < kBlocks) {
            const auto offset = stream.at - stream_at;
            if (offset + thp::kMostStream > kMostInAStretch) break;
            auto next = stream;
            next.base = bases[component];
            one = thp::read_block(readers[component]->which, next, bytes + offset, books[component][0], books[component][1], zigzag[component], blocks[block]);
            count += static_cast<std::int32_t>(one);
            if (!one || total + count > left) break;
            stream = next, bases[component] = next.base;
        } else {
            if (total + count + static_cast<std::int32_t>(thp::kMostInTransform) > left) break;
            const bool low = block == 2 || block == 3;
            const auto x = component ? kSide / 2 * number : kSide * number + 8 * (block & 1);
            one = (low ? lower : upper).draw(low ? thp::Which::LowerTransform : thp::Which::Transform, blocks[block], video.factors[component],
                                             picture[component] + 4 * x, component ? half : width);
            if (!one) break;
            count += static_cast<std::int32_t>(one);
            drawn = static_cast<std::uint32_t>(component);
        }
        total += count;
        any = true;
        ++step;
    }
    if (!any) return 0;

    put(info + kPosition, stream.at), put(info + kPosition + 4, stream.word), put(info + kPosition + 8, stream.bit);
    for (std::uint32_t i = 0; i < kComponents; ++i) put16(info + kBaseOf + kNext * i, bases[i]);
    if (restarts) put16(info + kToRestart, to_restart);
    if (drawn < kComponents) {
        put(own + where[6], drawn ? half : width), put(own + where[8], picture_at[drawn]), put(own + where[9], tables[drawn]);
        // Where the last pixels went: in this macroblock, or in the one before.
        const auto last = step > kBlocks ? number : number - 1;
        r[loop.place] = (drawn ? kSide / 2 : kSide) * last;
    }
    r[loop.number] = number;
    state.pc = 0x80000000u + loop.body + 4 * (ended ? loop.words - thp::kLoopEnd : thp::start_of(step));
    chain.left -= total - 1;  // the exit counts the other one
    return 1;
}

}  // namespace ezy::gc
