#pragma once

#include <array>
#include <cstdint>
#include <span>

// The loops where Nintendo's video library (THP) spends its time, as the Wii's SDK has them: the two
// of the inverse cosine transform, in paired singles, and the one that reads the codes of a block
// of luminance. A game with videos on its menus spends half of its processor there. GekkoJit
// recognizes them and runs these instead: the same operations in the same order, each rounded to a
// single as there, so the same pixels.
namespace ezy::gc::thp {

enum class Loop : std::uint8_t { None, Rows, Columns, Codes };
// The loop whose first instruction is at `at`, if it is there whole as the SDK has it.
[[nodiscard]] Loop loop_at(std::span<const std::uint8_t> ram, std::size_t at);
// From its first instruction to what follows it.
[[nodiscard]] constexpr std::uint32_t loop_bytes(Loop loop) {
    return loop == Loop::Rows ? 0x220 : loop == Loop::Columns ? 0x16C : 0x2D4;
}

// What FPR25 to FPR29 hold: the bias, -2 cos..., 2 (cos... - cos...), 2 cos(pi / 8) and sqrt(2).
using Constants = std::array<float, 5>;

// Both are only for hosts with FMA (jit::host_has_fma()), rounding to nearest. They give the
// instructions that the game would have run, or 0 if a number may be too large or too small for
// plain arithmetic: then nothing is written.
//
// `rows` rows of 8 coefficients (big-endian s16, times `scale`) and of their factors (floats), into
// as many floats.
unsigned transform_rows(const std::uint8_t* in, const std::uint8_t* factors, std::uint8_t* out, unsigned rows,
                        const Constants& constants, float scale);
// `pairs` pairs of columns of those floats, 32 bytes apart. Each gives two pixels (times `scale`)
// per row: the first four rows 8 bytes apart from `top` on, the others from `bottom` on.
unsigned transform_columns(const std::uint8_t* in, std::uint8_t* top, std::uint8_t* bottom, unsigned pairs,
                           const Constants& constants, float scale);

// The Huffman codes of a block: runs of zeros and the coefficients between them.
struct Codes {
    // The word being read (`bit`, from 1 to 33, is the next of its bits) and the address it is at.
    std::uint32_t word = 0, bit = 0, at = 0;
    std::uint32_t place = 0;  // of the next coefficient, in zigzag order
};
struct CodeTables {
    const std::uint8_t* table = nullptr;   // kTableBytes: the short codes and, for the others, where each length ends
    const std::uint8_t* values = nullptr;  // 256 of them
    const std::uint8_t* zigzag = nullptr;  // kZigzagBytes
};
inline constexpr std::uint32_t kTableBytes = 216, kValuesAt = 64, kZigzagBytes = 80;
// Host memory of the 4 KiB of the guest's that hold an address, or nullptr.
using FindPage = const std::uint8_t* (*)(void* owner, std::uint32_t page);
// Reads codes into `out` (64 big-endian s16) until the block ends, or `most` instructions of the
// game's would have run, or there is something unusual ahead. True if it ended. `codes` is where it
// stopped, always between two codes, and `count` gets those instructions.
bool read_codes(Codes& codes, const CodeTables& tables, std::uint8_t* out, FindPage find, void* owner, unsigned most, unsigned& count);

}  // namespace ezy::gc::thp
