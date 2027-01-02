#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "jit/context.hpp"

// Public header of ezy_jit: a linear IR that knows no guest CPU and never includes AsmJit.
namespace ezy::jit {

// Floats exist for the PowerPC front-end; the builder rejects them until they are supported.
enum class Type : std::uint8_t { I32, I64, F32, F64, F32x2 };
enum class Cond : std::uint8_t { Eq, Ne, LtS, LtU, LeS, GtS, GeS, GeU };
enum class Op : std::uint8_t {
    Const, LoadGuest, StoreGuest, LoadContext, StoreContext,
    Add, Sub, And, Or, Xor, Nor, Shl, Shr, Sar, Rol, Mul, MulHiS, MulHiU,
    Sext8, Sext16, Sext32, Zext32, Trunc,           // to the result type
    Compare, OrderBits, Select, OverflowAdd, OverflowSub, CarryAdd,
    AddOffset, GuardRam, LoadRam, LoadChecked, StoreRam, StoreChecked, MapAddress, Barrier, NoteRamWrite, Call,
    WidenSingles, PackSingles, FloatMath, FloatOrder, ForgetPair, ExitIf, Exit,
};

enum class SingleLayout : std::uint8_t { Duplicate, HighLow, AppendOne };
enum class SingleStore : std::uint8_t { Scalar, First, Pair };

struct Value { std::uint32_t id = ~0U; };
using ExitId = std::uint32_t;
inline constexpr ExitId kNoExit = ~0U;
using Helper = std::uint64_t (*)(Context*, std::uint64_t, std::uint64_t, std::uint64_t) noexcept;

// PowerPC arithmetic on guest registers, two doubles each, at these guest offsets: d = a + b,
// a - b, a / b, a * c, a * c + b or a * c - b. Handled inline only while the rounding mode, the low
// two bits of the byte at guest offset `mode`, is 0 (to nearest; known without check_mode) and every
// lane is an exact case: the result a zero or in the normal range of its format, `c` of a
// single operation already a 24-bit value, a fused result not halfway between two singles.
// Anything else calls `slow` (nullptr: never inline) with the two arguments, before d changes.
// The others, never negated:
// - Sum0, Sum1 (pair, single): the first lane of a plus the second of b in lane 0 or 1 of d, with
//   the other lane from c. The note gets the sum.
// - Round (not pair, single): b, with FPSCR[FI], [FR] and [XX] in the word at `mode`; `slow` if it
//   has to set XX.
// - Select: in each lane c if a >= 0, else b. No note; without `pair` the second lane stays.
// - Merge: lane `left` of a and lane `right` of b, as they are. No note, never `slow`.
struct FloatOp {
    enum class Kind : std::uint8_t { Add, Sub, Div, Sum0, Sum1, Round, Select, Merge, Mul, MulAdd, MulSub };
    enum class Factor : std::uint8_t { Same, First, Second };  // the lane of c each lane uses
    Kind kind{};
    Factor factor{};
    bool pair = false;     // both lanes; otherwise the first, copied to the second if `single`
    bool single = false;   // round the result to a single
    bool negate = false;   // after rounding
    bool check_mode = true;
    std::uint8_t left = 0, right = 0;
    std::uint32_t d = 0, a = 0, b = 0, c = 0, mode = 0;
    // 16 bytes that receive the first lane of an inline result, then eight zero bytes.
    std::uint32_t note = 0;
    Helper slow = nullptr;
    std::uint64_t arg0 = 0, arg1 = 0;
};
[[nodiscard]] bool host_has_fma();

// What a checked access may reach, always at an aligned address: RAM in [0, limit), for a store
// without compiled code (WriteMarks::code_lines); Context::scratchpad, `scratchpad_size` bytes
// at `scratchpad`; and for a store Context::gather, through the 4 KiB window at `gather`.
struct AccessCheck {
    unsigned alignment = 1;
    std::uint32_t limit = 0;     // the whole access must fit below it
    std::uint32_t gather = 0;
    // Where to leave after a store that filled the port, if Context::fill_gather asks for it.
    // Without it such a store is not done.
    ExitId filled = kNoExit;
    std::uint32_t scratchpad = 0, scratchpad_size = 0;
    bool far = false;  // after those, what Context::far_ram finds
};

// One IR instruction. Operands and the result are value ids.
struct Inst {
    static constexpr std::uint32_t kNone = ~0U;
    Op op = Op::Const;
    Type type = Type::I32;       // result type; for stores, the stored value's type
    std::uint8_t aux = 0;        // Cond, ContextField, or byte count of a RAM access or guest store (0: whole value)
    std::uint32_t result = kNone;
    std::uint32_t a = kNone, b = kNone, c = kNone;
    std::uint64_t imm = 0;       // constant, guest offset, Helper address, ExitId, Barrier flags, FloatOp index
    // LoadChecked, StoreChecked::imm: low 32 bits = slow exit, high 32 bits = AccessCheck index.
    // GuardRam::imm: low 32 bits = slow exit, high 32 bits = exclusive aligned bound.
    // Barrier::imm, MapAddress::imm: bit 0 = write; bits 32-63 = the exit its slow path takes.
    static constexpr unsigned kBarrierExitShift = 32;
};

// A verified block: the main body (ending in Exit) and one op list per exit. Exit `n`
// runs its ops and returns its tag, which defaults to `n`.
class IrBlock {
public:
    [[nodiscard]] const std::vector<Inst>& body() const { return body_; }
    [[nodiscard]] std::size_t exit_count() const { return exits_.size(); }
    [[nodiscard]] const std::vector<Inst>& exit_ops(ExitId exit) const { return exits_[exit].ops; }
    [[nodiscard]] std::uint32_t exit_tag(ExitId exit) const { return exits_[exit].tag; }
    [[nodiscard]] std::size_t value_count() const { return types_.size(); }
    [[nodiscard]] Type type_of(std::uint32_t value) const { return types_[value]; }
    [[nodiscard]] const FloatOp& float_op(const Inst& inst) const { return floats_[inst.imm]; }
    [[nodiscard]] const AccessCheck& access_check(const Inst& inst) const { return checks_[inst.imm >> 32]; }

private:
    friend class IrBuilder;
    IrBlock() = default;
    std::vector<Inst> body_;
    struct Exit {
        std::vector<Inst> ops;
        std::uint32_t tag;
    };
    std::vector<Exit> exits_;
    std::vector<Type> types_;
    std::vector<FloatOp> floats_;
    std::vector<AccessCheck> checks_;
};

// Builds an IrBlock. Every misuse throws std::logic_error: type errors when the op is
// added, structural errors at finish().
class IrBuilder {
public:
    Value constant(Type type, std::uint64_t value);
    Value load_guest(Type type, std::uint32_t offset);
    // bytes: 0 stores the whole value; 1, 2 or 4 store its low bytes (within its width).
    void store_guest(std::uint32_t offset, Value value, unsigned bytes = 0);
    Value load_context(ContextField field);                 // I64
    void store_context(ContextField field, Value value);
    Value binary(Op op, Value a, Value b);                  // same type; shifts mask the amount by width-1
    Value convert(Op op, Type to, Value v);                 // Sext8/16 (to any), Sext32/Zext32 (to I64), Trunc (to I32)
    // One-hot less/equal/greater result for a pair of I32s (8/2/4).
    Value order_bits(Value a, Value b, bool is_unsigned);
    Value compare(Cond cond, Value a, Value b);             // I32 0/1
    Value select(Value cond, Value if_true, Value if_false);  // cond is I32, nonzero = true
    Value overflow(Op add_or_sub, Value a, Value b);        // I32 0/1, signed, at the operands' width
    Value carry_add(Value a, Value b);                      // I32 0/1, unsigned carry out
    Value add_offset(Value base, std::uint32_t displacement); // I32, wraps at 32 bits
    // Jump to slow unless the entire naturally aligned access fits in [0, limit).
    // As with load_ram, limit must not exceed the backing RAM size.
    void guard_ram(Value paddr, unsigned bytes, std::uint32_t limit, ExitId slow);
    Value load_ram(Type type, Value paddr, unsigned bytes); // big-endian, zero-extended; paddr is I32, checked by the front-end
    void store_ram(Value paddr, Value value, unsigned bytes);  // the low `bytes` of value, big-endian
    // guard_ram() and the access in one, or an access to what else the check allows. Any other
    // leaves through `slow` before it happens.
    Value load_checked(Type type, Value paddr, unsigned bytes, const AccessCheck& check, ExitId slow);
    void store_checked(Value paddr, Value value, unsigned bytes, const AccessCheck& check, ExitId slow);
    // The physical address (I32) of an aligned access at a 64-bit virtual one: RAM in the window
    // at 0xFFFFFFFF80000000 (MIPS kseg0), or a page of the lower 2 GiB that Context::address_map
    // has, which must be in RAM. Any other, or a misaligned one, leaves through `slow`.
    Value map_address(Value vaddr, unsigned bytes, bool write, ExitId slow);
    // paddr must be below Context::ram_size and the access must not cross a 4 KiB page;
    // the front-end checks this (like load_ram).
    // The renderer's memory barrier, inline and call-free (nothing to do without
    // Context::barrier): when the page has a packet newer than completed_seen (for a write,
    // the readers' too) or the renderer failed, the block leaves through `slow`, before the
    // access, for code that can wait (or rethrow). A jump, like exit_if().
    void barrier(Value paddr, unsigned bytes, bool write, ExitId slow);
    // Same precondition as barrier(): paddr below Context::ram_size, no 4 KiB page crossing.
    Value note_ram_write(Value paddr, unsigned bytes);      // I32: 1 if compiled code changed
    // Store two guest doubles from the low 32 bits (duplicate or append 1)
    // or the high and low 32 bits. Preserve NaN payloads and signed zeros.
    void widen_singles(std::uint32_t offset, Value bits, SingleLayout layout);
    // Gekko stfs (Scalar) or PSQ (First/Pair). Read guest double(s)
    // and return truncated bits in RAM order, first lane high for Pair.
    Value pack_singles(std::uint32_t offset, SingleStore format);
    void float_math(const FloatOp& op);                     // a fused kind needs host_has_fma()
    // One-hot less/equal/greater (8/2/4) of the first doubles at a and b. If they are unordered,
    // calls slow and gives 1. The other fields are not used.
    Value float_order(const FloatOp& op);
    // I64; use constant(I64, 0) for unused arguments. `keeps_pairs`: the helper changes no operand
    // of a FloatOp, but those that forget_pair() says after it.
    Value call(Helper helper, Value a, Value b, Value c, bool keeps_pairs = false);
    void forget_pair(std::uint32_t offset);                 // the 16 bytes at that guest offset
    ExitId add_exit();                                      // return the sequential exit id
    ExitId add_exit(std::uint32_t tag);                     // return a caller-defined constant instead
    void begin_exit(ExitId exit);                           // ops until end_exit() run only on that exit
    void end_exit();
    void exit_if(Value cond, ExitId exit);                  // cond is I32, nonzero = take the exit
    void exit(ExitId exit);                                 // last op of the main body
    [[nodiscard]] IrBlock finish();                         // verifies and resets the builder

private:
    static constexpr std::uint32_t kBody = ~0U;
    struct ValueInfo {
        Type type;
        std::uint32_t region;    // kBody or the exit that defined it
        std::uint32_t position;  // index in its region's op list
    };
    struct ExitInfo {
        bool opened = false;
        std::uint32_t needs = 0;               // jumps must come at or after this body index
        std::uint32_t first_jump = Inst::kNone;
    };

    Type use(Value value);
    Value define(Inst inst);
    void push(Inst inst);
    std::vector<Inst>& ops();
    void check_exit(ExitId exit) const;
    std::uint64_t add_check(Value paddr, unsigned bytes, const AccessCheck& check, ExitId slow);

    std::vector<Inst> body_;
    std::vector<IrBlock::Exit> exit_ops_;
    std::vector<ExitInfo> exits_;
    std::vector<ValueInfo> values_;
    std::vector<FloatOp> floats_;
    std::vector<AccessCheck> checks_;
    std::uint32_t region_ = kBody;
    bool terminated_ = false;
};

}  // namespace ezy::jit
