#pragma once

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <memory>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "gc/gekko/known_code.hpp"
#include "gc/gekko/thp.hpp"
#include "gc/mem1_writes.hpp"
#include "jit/block_cache.hpp"

namespace ezy::gc {

class Gekko;
struct GekkoState;

// Compiles integer and floating-point code, guarded MEM1 accesses and branches. The caller supplies the
// cycle limit before an event or interrupt can be observed. Zero means to interpret one step.
class GekkoJit {
public:
    // Tracking requires all writers to notify writes(); blocks then jump straight to each other.
    // Standalone callers with arbitrary mutable RAM use byte validation, and every block returns
    // to run_chain().
    static constexpr std::uint32_t kBlockWords = 64;  // the longest block
    explicit GekkoJit(std::span<std::uint8_t> ram, std::uint32_t min_words = 2, bool track_writes = false);
    Mem1Writes writes() {
        return {generations_, code_lines_, [](void* self, std::size_t at, std::size_t bytes) noexcept {
                    static_cast<GekkoJit*>(self)->code_written(at, bytes);
                }, this};
    }
    // RAM may have changed without a notification: compare every block's code again.
    void recheck_code();
    [[nodiscard]] std::uint64_t partial_stores() const { return chain_->context.gathered; }
    [[nodiscard]] static bool available();
    [[nodiscard]] std::uint32_t run(Gekko& cpu, std::uint64_t cycle_limit, std::uint32_t cycles = 0);

    [[nodiscard]] std::uint64_t flushes() const { return cache_.stats().flushes; }
    [[nodiscard]] std::size_t code_bytes() const { return cache_.code().used(); }
    [[nodiscard]] std::size_t common_code_bytes() const { return cache_.code().used_by_common_paths(); }
    // Entries into native code. Blocks reached by a native link are not counted.
    [[nodiscard]] std::uint64_t entries() const { return entries_; }
    // Of those, the ones that continued a chain in an already translated block.
    [[nodiscard]] std::uint64_t linked_blocks() const { return linked_blocks_; }

    // Translations made and their time.
    [[nodiscard]] std::uint64_t compiled() const { return compiled_; }
    [[nodiscard]] std::uint64_t compile_ns() const { return compile_ns_; }

    // Translating a block takes tens of microseconds, and a game that enters a new place needs
    // hundreds at once. prepare() does it in time nobody misses, between fields: first the blocks
    // earlier sessions ran, as soon as their code is in RAM; then those the code already
    // translated leads to. False if there is nothing left to do for now.
    bool prepare(std::chrono::steady_clock::time_point until);
    void set_known_code(std::vector<KnownBlock> blocks);
    // What earlier sessions ran, then what this one has added, in the order of its first use.
    [[nodiscard]] const std::vector<KnownBlock>& known_code() const { return known_; }
    // How many translations prepare() has made, and how many of them have been run.
    [[nodiscard]] std::uint64_t prepared() const { return prepared_; }
    [[nodiscard]] std::uint64_t prepared_used() const { return prepared_used_; }
    // The guest address of the block whose common path is at this address, or 0. For profiles.
    [[nodiscard]] std::uint32_t block_at(std::uintptr_t native) const;
    // Whether native code for `pc` waits to be run.
    [[nodiscard]] bool translated(std::uint32_t pc) const {
        const auto physical = pc - 0x80000000u;
        if (physical >= ram_.size() || (physical & 3u)) return false;
        const auto number = numbers_[physical >> 2];
        return number && linked_[number].valid && linked_[number].fn;
    }

    // The last run ended at a store that completes a burst of the write-gather pipe and only the
    // interpreter can run.
    [[nodiscard]] bool interpret_next() const { return interpret_next_; }
    // Throws what a device threw during the last run, at the store in cpu.pc().
    void check(const Gekko& cpu);

    // Run consecutive hot blocks without tracing. last receives the final instruction PC.
    // `cycles`: how many the time base in the state is behind, less than a tick (12).
    [[nodiscard]] std::uint32_t run_chain(Gekko& cpu, std::uint64_t cycle_limit, std::uint32_t& last, std::uint32_t cycles = 0);

    // Frequency is only a scheduling hint. Aliases may affect compilation timing,
    // never the block chosen (run verifies its address and code generation).
    bool ready(std::uint32_t pc) {
        auto& hits = visits_[(pc >> 2) % visits_.size()];
        if (hits == kThreshold) return true;
        ++hits;
        return false;
    }
    // Without counting a visit.
    [[nodiscard]] bool hot(std::uint32_t pc) const { return visits_[(pc >> 2) % visits_.size()] == kThreshold; }
    // Whether the instruction at `pc` is known to need the interpreter, always or just now.
    [[nodiscard]] bool interpreted(std::uint32_t pc) const {
        const auto physical = pc - 0x80000000u;
        if (physical >= ram_.size() || (physical & 3u)) return false;
        const auto number = numbers_[physical >> 2];
        return number && linked_[number].words && (!linked_[number].fn || !linked_[number].valid);
    }
    void cool(std::uint32_t pc) { visits_[(pc >> 2) % visits_.size()] = 0; }
    // After one failure of a block that can run: an access to a device, or a unit switched off.
    void pause(std::uint32_t pc) { visits_[(pc >> 2) % visits_.size()] = kThreshold - 8; }

private:
    // What runs at one guest address.
    struct Translation {
        const std::uint32_t* code = nullptr;
        jit::BlockFn fn = nullptr;       // null: the interpreter has to run that instruction
        std::uint32_t words = 0;
        std::uint32_t requirements = 0;
        std::uint32_t physical = 0;
        bool valid = false;
        bool split = false;  // it ends before the first instruction that needs a unit
        bool unused = false;   // prepare() made it, and no block jumps to it before run_chain() has
        bool cooling = false;  // it failed: only run_chain() brings it back
    };
    // The start of the arena, which generated code addresses from the context register.
    struct Chain {
        jit::Context context;
        std::int32_t left;      // instructions the chain may still run
        std::uint32_t blocked;  // requirements that do not hold now
        std::uint32_t last;     // the last instruction before the latest link
        std::uint32_t current;  // number of the block entered; at an exit without a link, of the one that left
        std::uint32_t clock;    // the cycles since the time base in the state are clock - left
        GekkoJit* owner;
    };
    struct Dispatcher {
        std::uint32_t (*enter)(Chain*) noexcept = nullptr;
        std::uintptr_t leave = 0, miss = 0;
    };
    static constexpr std::uint32_t kMissed = 127;  // no exit retires so many instructions
    static Dispatcher make_dispatcher(std::int32_t targets);

    static std::uint64_t system_call(jit::Context* ctx, std::uint64_t pc, std::uint64_t, std::uint64_t) noexcept;
    static std::uint64_t time_base(jit::Context* ctx, std::uint64_t before, std::uint64_t upper, std::uint64_t) noexcept;
    // In gekko_video.cpp.
    static std::uint64_t video_loop(jit::Context* ctx, std::uint64_t ram_size, std::uint64_t index, std::uint64_t step) noexcept;
    static std::uint64_t video_function(jit::Context* ctx, std::uint64_t ram_size, std::uint64_t index, std::uint64_t) noexcept;
    static std::uint32_t fill_gather(jit::Context* ctx, std::uint64_t value, std::uint32_t bytes) noexcept;
    [[nodiscard]] static bool interrupted(const GekkoState& state);
    std::uint32_t execute(Gekko& cpu, std::uint64_t cycle_limit, std::uint32_t& last, bool trace, std::uint32_t cycles);
    const jit::Block& compile(std::uint32_t physical, std::uint32_t key, std::uint32_t number);
    [[nodiscard]] bool same_code(const Translation& t) const;
    std::uint32_t number_of(std::uint32_t physical);
    Translation& translate(std::uint32_t physical, std::uint32_t key);
    void remember(const Translation& t);
    void prepare_block(std::uint32_t physical, bool split);
    void drop(std::uint32_t number);
    void drop_all();
    void code_written(std::size_t at, std::size_t bytes) noexcept;
    void flush();
    [[nodiscard]] std::int32_t offset(const void* p) const {
        return static_cast<std::int32_t>(static_cast<const std::uint8_t*>(p) - reinterpret_cast<const std::uint8_t*>(chain_));
    }

    static constexpr std::uint8_t kThreshold = 192;
    std::vector<std::uint8_t> visits_ = std::vector<std::uint8_t>(256 * 1024);

    // The functions of the video library found so far, and what they have prepared.
    struct Video {
        // `written`: the writes to the pages they are in, when they were last looked at.
        struct KnownFunction {
            thp::Function function;
            std::uint64_t written = 0;
        };
        struct KnownLoop {
            thp::Loop loop;
            std::uint64_t written = 0;
        };
        std::vector<KnownFunction> functions;
        std::vector<KnownLoop> loops;
        std::array<thp::Codebook, 6> codes;  // two of each component
        std::array<thp::Factors, 4> factors;
        const thp::Codebook* codes_of(const std::uint8_t* const (&tables)[2], const std::uint8_t* const (&values)[2], std::size_t component);
    } video_;
    std::span<std::uint8_t> ram_;
    // Up to where code is linked, and the memory of the blocks compiled for all of it.
    std::uint32_t code_limit_, data_limit_;
    std::uint32_t min_words_;
    jit::BlockCache cache_;
    // One zeroed allocation: Chain, a write generation per page, a code mark per 32 bytes, a
    // block number per RAM word (0: none) and where each number's code is. The system commits
    // its pages as they are used.
    struct Free {
        void operator()(void* p) const { std::free(p); }
    };
    std::unique_ptr<void, Free> storage_;
    Chain* chain_ = nullptr;
    std::uint64_t* generations_ = nullptr;
    std::uint8_t* code_lines_ = nullptr;
    std::uint32_t* numbers_ = nullptr;
    std::uint64_t* targets_ = nullptr;  // by number: native code, or dispatcher_.miss
    Dispatcher dispatcher_;             // no enter: blocks are not linked

    // Linked blocks: by number, valid until somebody writes to their code.
    std::vector<Translation> linked_{1};
    std::uint32_t linked_key_ = 0;
    // The others: compiled for any address and compared with RAM at each entry.
    std::unordered_map<std::uint64_t, Translation> unlinked_;

    // prepare()'s: the known blocks with their (address, hash) and where it goes on in each list.
    std::vector<KnownBlock> known_;
    std::unordered_set<std::uint64_t> known_keys_;
    std::size_t next_known_ = 0;
    std::uint32_t next_target_ = 1;   // into linked_
    std::vector<std::uint32_t> returns_, after_;  // what follows the calls and the other ends of blocks
    int rest_ = 0;                    // calls without looking at the known blocks again
    bool pass_found_ = false;
    bool linking_ = false;            // linked_key_ is the game's
    std::uint64_t prepared_ = 0, prepared_used_ = 0;

    std::uint64_t compiled_ = 0, compile_ns_ = 0;
    std::uint64_t entries_ = 0, linked_blocks_ = 0;
    bool interpret_next_ = false;
    std::exception_ptr failure_;
};

}  // namespace ezy::gc
