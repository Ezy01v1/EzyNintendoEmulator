#pragma once

#include <cstdint>
#include <cstdlib>
#include <memory>
#include <span>
#include <vector>

#include "gc/mem1_writes.hpp"
#include "jit/block_cache.hpp"

namespace ezy::gc {

class Gekko;

// Compiles integer and floating-point code, guarded MEM1 accesses and branches. The caller supplies the
// cycle limit before an event or interrupt can be observed. Zero means to interpret one step.
class GekkoJit {
public:
    // Tracking requires all writers to notify writes() during a field; blocks then jump straight
    // to each other. Standalone callers with arbitrary mutable RAM use byte validation, and
    // every block returns to run_chain().
    explicit GekkoJit(std::span<std::uint8_t> ram, std::uint32_t min_words = 2, bool track_writes = false);
    Mem1Writes writes() { return {generations_}; }
    // RAM may have changed without a notification: compare every block's code again.
    void recheck_code();
    [[nodiscard]] std::uint64_t partial_stores() const { return chain_->context.gathered; }
    [[nodiscard]] static bool available();
    [[nodiscard]] std::uint32_t run(Gekko& cpu, std::uint64_t cycle_limit);

    [[nodiscard]] std::uint64_t flushes() const { return cache_.stats().flushes; }
    [[nodiscard]] std::size_t code_bytes() const { return cache_.code().used(); }
    // Entries into native code. Blocks reached by a native link are not counted.
    [[nodiscard]] std::uint64_t entries() const { return entries_; }
    // Of those, the ones that continued a chain in an already translated block.
    [[nodiscard]] std::uint64_t linked_blocks() const { return linked_blocks_; }

    // Translations made and their time.
    [[nodiscard]] std::uint64_t compiled() const { return compiled_; }
    [[nodiscard]] std::uint64_t compile_ns() const { return compile_ns_; }

    // The last run ended at a store that completes a burst of the write-gather pipe: only the
    // interpreter can run that one.
    [[nodiscard]] bool interpret_next() const { return interpret_next_; }

    // Run consecutive hot blocks without tracing. last receives the final instruction PC.
    [[nodiscard]] std::uint32_t run_chain(Gekko& cpu, std::uint64_t cycle_limit, std::uint32_t& last);

    // Frequency is only a scheduling hint. Aliases may affect compilation timing,
    // never the block chosen (run verifies its address and code generation).
    bool ready(std::uint32_t pc) {
        auto& hits = visits_[(pc >> 2) % visits_.size()];
        if (hits == kThreshold) return true;
        ++hits;
        return false;
    }
    void cool(std::uint32_t pc) { visits_[(pc >> 2) % visits_.size()] = 0; }

private:
    // The current translation at one guest address. Native links read it, so its place and
    // layout are part of the generated code.
    struct Slot {
        const std::uint32_t* code;
        jit::BlockFn fn;
        std::uint32_t tag;           // slot_tag(), or 0: not to be entered by a link
        std::uint32_t requirements;  // the high byte holds the instruction count
        std::uint64_t generation;
        std::uint32_t words() const { return requirements >> 24; }
    };
    static_assert(sizeof(Slot) == 32);
    // The start of the arena, which generated code addresses from the context register.
    struct Chain {
        jit::Context context;
        std::int32_t left;      // instructions the chain may still run; 0 stops every link
        std::uint32_t blocked;  // requirements that do not hold now
        std::uint32_t last;     // the last instruction before the latest link
        std::uint32_t current;  // byte offset of the block entered, from the first slot
    };
    struct Dispatcher {
        std::uint32_t (*enter)(Chain*) noexcept = nullptr;
        std::uintptr_t leave = 0;
    };
    static Dispatcher make_dispatcher(std::int32_t slots);

    std::uint32_t execute(Gekko& cpu, std::uint64_t cycle_limit, std::uint32_t& last, bool trace);
    const jit::Block& compile(std::uint32_t physical, std::uint32_t key);
    bool valid(Slot& slot, std::uint32_t physical) const;
    std::uint32_t slot_index(std::uint32_t physical);
    std::uint32_t resolve(std::uint32_t physical, std::uint32_t key);
    void flush();

    static constexpr std::uint8_t kThreshold = 192;
    std::vector<std::uint8_t> visits_ = std::vector<std::uint8_t>(256 * 1024);

    std::span<std::uint8_t> ram_;
    std::uint32_t min_words_;
    jit::BlockCache cache_;
    // One zeroed allocation: Chain, a write generation per page, a slot index per RAM word (0:
    // none) and the slots. The system commits its pages as they are used.
    struct Free {
        void operator()(void* p) const { std::free(p); }
    };
    std::unique_ptr<void, Free> storage_;
    Chain* chain_ = nullptr;
    std::uint64_t* page_generations_ = nullptr;
    std::uint64_t* generations_ = nullptr;  // null: validate bytes
    std::uint32_t* slot_of_ = nullptr;
    Slot* slots_ = nullptr;
    std::vector<std::uint32_t> slot_address_{0};  // slot 0 is never used
    Dispatcher dispatcher_;

    std::uint64_t compiled_ = 0, compile_ns_ = 0;
    std::uint64_t entries_ = 0, linked_blocks_ = 0;
    bool interpret_next_ = false;
};

}  // namespace ezy::gc
