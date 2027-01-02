#pragma once

#include <array>
#include <cstdint>
#include <span>

// The functions where Nintendo's video library (THP) spends its time, as the Wii's SDK has them: the
// three that read a block of coefficients, each for one of the color components, the two that turn
// one into pixels, with an inverse cosine transform in paired singles, and the loops that call them
// for each macroblock of a row. A game with videos on its menus spends half of its processor there.
// GekkoJit recognizes them and runs these instead: the same operations in the same order, each rounded
// to a single as there, so the same pixels. All of them count the instructions that the game would
// have run.
namespace ezy::gc::thp {

enum class Which : std::uint8_t { None, Luminance, Blue, Red, Transform, LowerTransform };
struct Function {
    Which which = Which::None;
    std::uint32_t at = 0, bytes = 0;  // in memory
    // Where its variables near r2 are, and those near r13; and each of them from there, in the order
    // it reads them.
    struct Near {
        std::int32_t start = 0;
        std::uint32_t bytes = 0;
        bool operator==(const Near&) const = default;
    } near2, near13;
    std::array<std::uint16_t, 10> variables{};
    // At a fixed address: the zigzag order, or the floats halfway through the transform.
    std::uint32_t table = 0;
    bool operator==(const Function&) const = default;
};
// The function that starts at `at`, if it is there whole as the SDK has it.
[[nodiscard]] Function function_at(std::span<const std::uint8_t> ram, std::size_t at);

// The body of a loop over the macroblocks of a row: six blocks and their pixels.
struct Loop {
    std::uint32_t words = 0;  // 0: none. With the kLoopEnd of its end
    std::uint32_t body = 0;   // where it is in memory
    // The registers with the number of the macroblock, its place in the picture, the width of the
    // luminance and of the colors, and where the coefficients and the pixels go.
    std::uint8_t number = 0, place = 0, width = 0, half = 0, coefficients = 0, pictures = 0;
    std::uint8_t counting = 0;  // the instructions to count down to a restart of the codes
    Function variables;         // its own, not in the order of any function
    Function luminance, blue, red, upper, lower;
    bool operator==(const Loop&) const = default;
};
inline constexpr std::uint32_t kLoopBody = 65, kLoopEnd = 6;  // instructions of its own for each one
// It calls a function in each of these steps, with the instruction of this number. The next step
// starts after it. Where each one starts, nothing matters in the registers that functions may change.
inline constexpr std::array<std::uint8_t, 12> kSteps{2, 5, 8, 11, 14, 17, 29, 32, 35, 38, 50, 60};
constexpr std::uint32_t start_of(std::size_t step) { return step ? kSteps[step - 1] + 1u : 0; }
// The loop with a step that starts at `at`, which is in `step`; kSteps.size() is what comes after all.
[[nodiscard]] Loop loop_at(std::span<const std::uint8_t> ram, std::size_t at, std::size_t& step);

// A table of Huffman codes, prepared to find most of them in one step.
class Codebook {
public:
    // In the game's memory: the codes up to 5 bits, where the values are (at kValuesAt), and where
    // each length ends.
    static constexpr std::uint32_t kTableBytes = 216, kValuesAt = 64, kValues = 256;
    // Prepares it again only if they have changed. False if it is not a whole code.
    bool load(const std::uint8_t* table, const std::uint8_t* values);

private:
    friend struct BlockReader;
    static constexpr unsigned kDirectBits = 10;
    struct Entry {
        std::uint8_t value = 0, length = 0;  // 0: longer
    };
    [[nodiscard]] Entry find(std::uint32_t bits, unsigned first, unsigned last) const;  // the next 16 bits
    std::array<std::uint8_t, kTableBytes> table_{};
    std::array<std::uint8_t, kValues> values_{};
    bool good_ = false;
    std::array<Entry, 1u << kDirectBits> direct_{};
};

// Where a stream of codes is: the word being read, the next of its bits (from 1, the highest, to 33)
// and its address. `base` is the first coefficient of the last block of the same component.
struct Stream {
    std::uint32_t word = 0, bit = 0, at = 0;
    std::uint16_t base = 0;
};
inline constexpr std::uint32_t kZigzagBytes = 64, kBlockBytes = 128;
// No block takes so many bytes of the stream from its word on, with what is read at a time.
inline constexpr std::uint32_t kMostStream = 272;
// Reads a block from `bytes`, which start with the stream's word, into `out` (64 big-endian s16), with
// the codes of its first coefficient and those of the others. Gives the instructions, or 0, with the
// stream as it was, if there is something unusual in it.
unsigned read_block(Which which, Stream& stream, const std::uint8_t* bytes, const Codebook& first, const Codebook& others,
                    const std::uint8_t* zigzag, std::uint8_t* out);

// What FPR25 to FPR29 hold: the bias, -2 cos..., 2 (cos... - cos...), 2 cos(pi / 8) and sqrt(2).
using Constants = std::array<float, 5>;
// The 64 factors (big-endian floats) of a block's coefficients, prepared for transform().
struct Factors {
    static constexpr std::uint32_t kBytes = 256;
    // Prepares them again only if they have changed. False if any is too large or too small.
    bool load(const std::uint8_t* from);
    alignas(32) std::array<std::uint8_t, kBytes> raw{};
    alignas(32) std::array<float, 64> columns{};
    bool good = false;
};
// 64 coefficients (big-endian s16, times `in_scale`) into 8x8 pixels (times `out_scale`): four rows 8
// bytes apart from `top` on, the others from `bottom` on. `middle` gets the 64 floats between both
// steps. Only for hosts with FMA (jit::host_has_fma()), rounding to nearest. Gives the instructions, up
// to kMostInTransform, or 0, with nothing written, if a number may get too large or too small for plain
// arithmetic.
inline constexpr std::uint32_t kMostInTransform = 700;
unsigned transform(Which which, const std::uint8_t* in, const Factors& factors, std::uint8_t* middle, std::uint8_t* top,
                   std::uint8_t* bottom, const Constants& constants, float in_scale, float out_scale);

}  // namespace ezy::gc::thp
