#include "n64/rsp_jit.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <unordered_map>
#include <utility>
#include <vector>

#include "n64/rsp_simd.hpp"

#if EZY_N64_RSP_JIT
#include <asmjit/x86.h>
#endif

namespace ezy::n64 {

#if EZY_N64_RSP_JIT
namespace {

using namespace asmjit;

constexpr std::uint32_t kPcMask = 0xFFC;
constexpr unsigned kMaxInstructions = 64;

struct Errors final : ErrorHandler {
    bool failed = false;
    void handle_error(Error, const char*, BaseEmitter*) override { failed = true; }
};

// The accesses that go around the end of DMEM.
std::uint32_t load_around(const std::uint8_t* dmem, std::uint32_t address, std::uint32_t width) noexcept {
    std::uint32_t value = 0;
    for (std::uint32_t i = 0; i < width; ++i) value = (value << 8) | dmem[(address + i) & 0xFFF];
    return value;
}
void store_around(std::uint8_t* dmem, std::uint32_t address, std::uint32_t value, std::uint32_t width) noexcept {
    for (std::uint32_t i = 0; i < width; ++i) dmem[(address + i) & 0xFFF] = static_cast<std::uint8_t>(value >> (8 * (width - 1 - i)));
}
void move_vector(RspSimd* vector, std::uint32_t word, std::uint32_t* scalar) noexcept { vector->execute(word, *scalar); }

enum class Kind { Plain, Branch, Other };

Kind classify(std::uint32_t word) {
    const unsigned rt = (word >> 16) & 31;
    switch (word >> 26) {
        case 0x00:
            switch (word & 63) {
                case 0x00: case 0x02: case 0x03: case 0x04: case 0x06: case 0x07:
                case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25: case 0x26: case 0x27:
                case 0x2A: case 0x2B: return Kind::Plain;
                case 0x08: case 0x09: return Kind::Branch;
                default: return Kind::Other;
            }
        case 0x01: return rt == 0 || rt == 1 || rt == 16 || rt == 17 ? Kind::Branch : Kind::Other;
        case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: return Kind::Branch;
        case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x0E: case 0x0F:
        case 0x12:
        case 0x20: case 0x21: case 0x23: case 0x24: case 0x25: case 0x27:
        case 0x28: case 0x29: case 0x2B:
        case 0x32: case 0x3A: return Kind::Plain;
        default: return Kind::Other;
    }
}

// Emits one block. rbx = the registers, rsi = DMEM, rdi = the vector unit, r12d = the next PC once
// a branch has decided it; the rest is scratch.
class Emitter {
public:
    explicit Emitter(x86::Assembler& a) : a_(a) {}

    void block(std::uint32_t pc, const std::vector<std::uint32_t>& words) {
        a_.push(x86::rbx), a_.push(x86::rsi), a_.push(x86::rdi), a_.push(x86::r12);
        a_.sub(x86::rsp, Imm(40));
        a_.mov(x86::rbx, x86::rcx), a_.mov(x86::rsi, x86::rdx), a_.mov(x86::rdi, x86::r8);
        bool branched = false;
        for (std::size_t i = 0; i < words.size(); ++i) {
            const auto at = static_cast<std::uint32_t>(pc + 4 * i);
            if (classify(words[i]) == Kind::Branch) branch(words[i], at), branched = true;
            else plain(words[i]);
        }
        if (branched) a_.mov(x86::eax, x86::r12d);
        else a_.mov(x86::eax, Imm((pc + 4 * words.size()) & kPcMask));
        a_.add(x86::rsp, Imm(40));
        a_.pop(x86::r12), a_.pop(x86::rdi), a_.pop(x86::rsi), a_.pop(x86::rbx);
        a_.ret();
    }

private:
    static x86::Mem gpr(unsigned index) { return x86::dword_ptr(x86::rbx, static_cast<std::int32_t>(4 * index)); }

    template <class Function>
    void call(Function* function) {
        a_.mov(x86::rax, Imm(reinterpret_cast<std::uint64_t>(function)));
        a_.call(x86::rax);
    }

    void branch(std::uint32_t word, std::uint32_t pc) {
        const unsigned op = word >> 26, rs = (word >> 21) & 31, rt = (word >> 16) & 31;
        const std::uint32_t link = (pc + 8) & kPcMask;
        if (op == 0) {  // JR, JALR
            a_.mov(x86::r12d, gpr(rs));
            a_.and_(x86::r12d, Imm(kPcMask));
            const unsigned rd = (word >> 11) & 31;
            if ((word & 63) == 0x09 && rd != 0) a_.mov(gpr(rd), Imm(link));
            return;
        }
        if (op == 2 || op == 3) {
            if (op == 3) a_.mov(gpr(31), Imm(link));
            a_.mov(x86::r12d, Imm((word << 2) & kPcMask));
            return;
        }
        const auto offset = static_cast<std::uint32_t>(static_cast<std::int16_t>(word));
        a_.mov(x86::eax, gpr(rs));
        if (op == 1 && (rt & 16)) a_.mov(gpr(31), Imm(link));
        a_.mov(x86::r12d, Imm(link));
        a_.mov(x86::ecx, Imm((pc + 4 + offset * 4) & kPcMask));
        if (op == 4 || op == 5) a_.cmp(x86::eax, gpr(rt));
        else a_.test(x86::eax, x86::eax);
        switch (op) {
            case 1: (rt & 1) ? a_.cmovns(x86::r12d, x86::ecx) : a_.cmovs(x86::r12d, x86::ecx); break;
            case 4: a_.cmove(x86::r12d, x86::ecx); break;
            case 5: a_.cmovne(x86::r12d, x86::ecx); break;
            case 6: a_.cmovle(x86::r12d, x86::ecx); break;
            default: a_.cmovg(x86::r12d, x86::ecx); break;
        }
    }

    void plain(std::uint32_t word) {
        const unsigned op = word >> 26;
        if (op == 0) return special(word);
        if (op < 0x10) return immediate(word);
        if (op == 0x12) return vector(word);
        if (op == 0x32 || op == 0x3A) return vector_memory(word);
        memory(word);
    }

    void special(std::uint32_t word) {
        const unsigned rs = (word >> 21) & 31, rt = (word >> 16) & 31, rd = (word >> 11) & 31, shift = (word >> 6) & 31;
        const unsigned function = word & 63;
        if (rd == 0) return;
        if (function < 8) {
            a_.mov(x86::eax, gpr(rt));
            if (function >= 4) a_.mov(x86::ecx, gpr(rs));  // the host masks the amount to 5 bits too
            switch (function) {
                case 0: a_.shl(x86::eax, Imm(shift)); break;
                case 2: a_.shr(x86::eax, Imm(shift)); break;
                case 3: a_.sar(x86::eax, Imm(shift)); break;
                case 4: a_.shl(x86::eax, x86::cl); break;
                case 6: a_.shr(x86::eax, x86::cl); break;
                default: a_.sar(x86::eax, x86::cl); break;
            }
            a_.mov(gpr(rd), x86::eax);
            return;
        }
        if (function >= 0x2A) {
            a_.xor_(x86::ecx, x86::ecx);
            a_.mov(x86::eax, gpr(rs));
            a_.cmp(x86::eax, gpr(rt));
            function == 0x2A ? a_.setl(x86::cl) : a_.setb(x86::cl);
            a_.mov(gpr(rd), x86::ecx);
            return;
        }
        a_.mov(x86::eax, gpr(rs));
        switch (function) {
            case 0x20: case 0x21: a_.add(x86::eax, gpr(rt)); break;
            case 0x22: case 0x23: a_.sub(x86::eax, gpr(rt)); break;
            case 0x24: a_.and_(x86::eax, gpr(rt)); break;
            case 0x25: a_.or_(x86::eax, gpr(rt)); break;
            case 0x26: a_.xor_(x86::eax, gpr(rt)); break;
            default: a_.or_(x86::eax, gpr(rt)); a_.not_(x86::eax); break;
        }
        a_.mov(gpr(rd), x86::eax);
    }

    void immediate(std::uint32_t word) {
        const unsigned op = word >> 26, rs = (word >> 21) & 31, rt = (word >> 16) & 31;
        const auto extended = static_cast<std::int32_t>(static_cast<std::int16_t>(word));
        const std::uint32_t low = word & 0xFFFF;
        if (rt == 0) return;
        if (op == 0x0F) {
            a_.mov(gpr(rt), Imm(low << 16));
            return;
        }
        if (op == 0x0A || op == 0x0B) {
            a_.xor_(x86::ecx, x86::ecx);
            a_.cmp(gpr(rs), Imm(extended));
            op == 0x0A ? a_.setl(x86::cl) : a_.setb(x86::cl);
            a_.mov(gpr(rt), x86::ecx);
            return;
        }
        a_.mov(x86::eax, gpr(rs));
        switch (op) {
            case 0x08: case 0x09: a_.add(x86::eax, Imm(extended)); break;
            case 0x0C: a_.and_(x86::eax, Imm(low)); break;
            case 0x0D: a_.or_(x86::eax, Imm(low)); break;
            default: a_.xor_(x86::eax, Imm(low)); break;
        }
        a_.mov(gpr(rt), x86::eax);
    }

    void memory(std::uint32_t word) {
        const unsigned op = word >> 26, rs = (word >> 21) & 31, rt = (word >> 16) & 31;
        const auto offset = static_cast<std::int32_t>(static_cast<std::int16_t>(word));
        const bool store = op >= 0x28;
        const std::uint32_t width = (op & 3) == 0 ? 1 : (op & 3) == 1 ? 2 : 4;
        if (!store && rt == 0) return;
        a_.mov(x86::edx, gpr(rs));
        if (offset != 0) a_.add(x86::edx, Imm(offset));
        a_.and_(x86::edx, Imm(0xFFF));
        const auto around = a_.new_label(), done = a_.new_label();
        if (width > 1) {
            a_.cmp(x86::edx, Imm(0x1000 - width));
            a_.ja(around);
        }
        const auto at = [&](std::uint32_t size) { return x86::Mem(x86::rsi, x86::rdx, 0, 0, size); };
        if (store) {
            a_.mov(x86::eax, gpr(rt));
            if (width == 4) a_.bswap(x86::eax), a_.mov(at(4), x86::eax);
            if (width == 2) a_.rol(x86::ax, Imm(8)), a_.mov(at(2), x86::ax);
            if (width == 1) a_.mov(at(1), x86::al);
        } else {
            if (width == 4) a_.mov(x86::eax, at(4)), a_.bswap(x86::eax);
            if (width == 2) a_.movzx(x86::eax, at(2)), a_.rol(x86::ax, Imm(8));
            if (width == 1) op == 0x20 ? a_.movsx(x86::eax, at(1)) : a_.movzx(x86::eax, at(1));
        }
        if (width > 1) {
            a_.jmp(done);
            a_.bind(around);
            a_.mov(x86::rcx, x86::rsi);
            if (store) {
                a_.mov(x86::r8d, gpr(rt)), a_.mov(x86::r9d, Imm(width));
                call(&store_around);
            } else {
                a_.mov(x86::r8d, Imm(width));
                call(&load_around);
            }
            a_.bind(done);
        }
        if (store) return;
        if (op == 0x21) a_.movsx(x86::eax, x86::ax);
        a_.mov(gpr(rt), x86::eax);
    }

    void vector(std::uint32_t word) {
        if (word & (1U << 25)) {
            a_.mov(x86::rcx, x86::rdi);
            a_.mov(x86::edx, Imm(word));
            call(RspSimd::alu_op(word));
            return;
        }
        const unsigned rt = (word >> 16) & 31;
        a_.mov(x86::rcx, x86::rdi);
        a_.mov(x86::edx, Imm(word));
        a_.lea(x86::r8, gpr(rt));
        call(&move_vector);
        if (rt == 0) a_.mov(gpr(0), Imm(0));
    }

    void vector_memory(std::uint32_t word) {
        a_.mov(x86::rcx, x86::rdi);
        a_.mov(x86::edx, Imm(word));
        a_.mov(x86::r8d, gpr((word >> 21) & 31));
        a_.mov(x86::r9, x86::rsi);
        call(RspSimd::memory_op(word));
    }

    x86::Assembler& a_;
};

}  // namespace

struct RspJit::Impl {
    // What a block was compiled from: its PC (branches depend on it) and its words, or the word
    // that no block can start with.
    struct Key {
        std::uint32_t pc = 0;
        std::vector<std::uint32_t> words;
        bool operator==(const Key&) const = default;
    };
    struct Hash {
        std::size_t operator()(const Key& key) const noexcept {
            std::uint64_t hash = 14695981039346656037ULL ^ key.pc;
            for (const auto word : key.words) hash = (hash ^ word) * 1099511628211ULL;
            return static_cast<std::size_t>(hash ^ hash >> 29);
        }
    };

    Stats stats;
    bool enabled = false;
    std::size_t budget = 0, bytes = 0;
    JitRuntime runtime;
    std::array<const Block*, 1024>& entries;  // RspJit::entries_
    explicit Impl(std::array<const Block*, 1024>& table) : entries(table) {}
    std::unordered_map<Key, Block, Hash> blocks;
    Block none;

    void flush() {
        entries = {};
        blocks.clear();
        // A soft reset of the pinned allocator can keep links to freed blocks.
        runtime.reset(ResetPolicy::kHard);
        bytes = 0;
        ++stats.cache_flushes;
    }

    Key wanted;  // kept for its storage

    const Key& read(std::uint32_t pc, std::span<const std::uint8_t, 4096> imem) {
        const auto word = [&](std::uint32_t at) {
            return std::uint32_t{imem[at]} << 24 | std::uint32_t{imem[at + 1]} << 16 | std::uint32_t{imem[at + 2]} << 8 | imem[at + 3];
        };
        Key& key = wanted;
        key.pc = pc, key.words.clear();
        for (std::uint32_t at = pc; at < 4096 && key.words.size() < kMaxInstructions; at += 4) {
            const std::uint32_t w = word(at);
            const Kind kind = classify(w);
            if (kind == Kind::Other) break;
            if (kind == Kind::Branch) {
                if (at + 4 < 4096 && classify(word(at + 4)) == Kind::Plain) key.words.push_back(w), key.words.push_back(word(at + 4));
                break;
            }
            key.words.push_back(w);
        }
        return key;
    }

    Block compile(const Key& key) {
        CodeHolder code;
        Errors errors;
        if (static_cast<unsigned>(code.init(runtime.environment(), runtime.cpu_features())) != 0) return {};
        code.set_error_handler(&errors);
        x86::Assembler a(&code);
        Emitter(a).block(key.pc, key.words);
        const auto size = code.code_size();
        if (errors.failed || size > budget) {
            enabled = false;
            return {};
        }
        Block block;
        if (static_cast<unsigned>(runtime.add(&block.function, &code)) != 0) {
            enabled = false;
            return {};
        }
        bytes += size;
        block.instructions = static_cast<std::uint32_t>(key.words.size());
        block.repeatable = std::all_of(key.words.begin(), key.words.end(), [](std::uint32_t word) {
            const unsigned op = word >> 26;
            return op < 0x10 || (op >= 0x20 && op <= 0x27);  // no COP2, no store
        });
        ++stats.compiled_blocks;
        return block;
    }

    const Block& find(std::uint32_t pc, std::span<const std::uint8_t, 4096> imem) {
        const Block*& entry = entries[pc / 4];
        if (entry) return *entry;
        const Key& key = read(pc, imem);
        if (key.words.empty()) return *(entry = &none);
        if (const auto found = blocks.find(key); found != blocks.end()) {
            ++stats.reused_blocks;
            return *(entry = &found->second);
        }
        const auto started = std::chrono::steady_clock::now();
        if (bytes >= budget) flush();
        const Block block = compile(key);
        stats.compile_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
        if (!block.function) return none;
        entry = &blocks.emplace(key, block).first->second;
        return *entry;
    }
};

RspJit::RspJit(bool deny_execution, std::size_t code_budget) : impl_(std::make_unique<Impl>(entries_)) {
    impl_->budget = code_budget;
    impl_->enabled = !deny_execution;
}
bool RspJit::available() const { return impl_->enabled; }
const RspJit::Block& RspJit::look_up(std::uint32_t pc, std::span<const std::uint8_t, 4096> imem) { return impl_->find(pc & kPcMask, imem); }
void RspJit::invalidate() {
    impl_->entries = {};
    ++impl_->stats.invalidations;
}
void RspJit::ran(std::uint32_t instructions) { impl_->stats.native_instructions += instructions; }
void RspJit::record_fallback() { ++impl_->stats.fallback_instructions; }
RspJit::Stats RspJit::stats() const { return impl_->stats; }

#else

struct RspJit::Impl {
    Block none;
};
RspJit::RspJit(bool, std::size_t) : impl_(std::make_unique<Impl>()) {}
bool RspJit::available() const { return false; }
const RspJit::Block& RspJit::look_up(std::uint32_t, std::span<const std::uint8_t, 4096>) { return impl_->none; }
void RspJit::invalidate() {}
void RspJit::ran(std::uint32_t) {}
void RspJit::record_fallback() {}
RspJit::Stats RspJit::stats() const { return {}; }

#endif

RspJit::~RspJit() = default;

}  // namespace ezy::n64
