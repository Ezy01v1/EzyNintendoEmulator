#pragma once

#include <array>
#include <cstdint>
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
    // Tracking requires all writers to notify writes() during a field.
    // Standalone callers with arbitrary mutable RAM use byte validation.
    explicit GekkoJit(std::span<std::uint8_t> ram, std::uint32_t min_words = 2, bool track_writes = false);
    Mem1Writes writes() { return {chain_.generations}; }
    void begin_field();
    [[nodiscard]] std::uint64_t direct_links() const { return chain_.direct_links; }
    [[nodiscard]] std::uint64_t partial_stores() const { return partial_stores_; }
    [[nodiscard]] static bool available();
    [[nodiscard]] std::uint32_t run(Gekko& cpu, std::uint64_t cycle_limit);

    [[nodiscard]] std::uint64_t flushes() const { return cache_.stats().flushes; }
    [[nodiscard]] std::size_t code_bytes() const { return cache_.code().used(); }
    [[nodiscard]] std::uint64_t short_blocks() const { return short_blocks_ + chain_.short_blocks; }
    [[nodiscard]] std::uint64_t blocks() const { return blocks_ + chain_.links; }
    [[nodiscard]] std::uint64_t linked_blocks() const { return linked_blocks_ + chain_.links; }
    [[nodiscard]] std::uint64_t threaded_links() const { return chain_.links; }

    // Translations made and their time.
    [[nodiscard]] std::uint64_t compiled() const { return compiled_; }
    [[nodiscard]] std::uint64_t compile_ns() const { return compile_ns_; }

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
    void cool(std::uint32_t pc) {
        visits_[(pc >> 2) % visits_.size()] = 0;
        dispatch_[(pc >> 2) & 0xFFFFu].tag |= kCold;
    }

private:
    template<bool Chain>
    std::uint32_t execute(Gekko& cpu, std::uint64_t cycle_limit, std::uint32_t& last);

    std::uint64_t compiled_ = 0, compile_ns_ = 0;
    static constexpr std::uint8_t kThreshold = 192;
    std::array<std::uint8_t, 256 * 1024> visits_{};
    const jit::Block& compile(std::uint32_t physical, bool full_ram);

    // Direct-mapped front of the sparse cache. A collision only causes a
    // normal lookup. Aligned addresses leave bit 0 for the RAM mode and
    // bit 1 for entries that cannot be entered through a hot link.
    static constexpr std::uint32_t kCold = 2;
    struct alignas(32) Dispatch {
        const std::uint32_t* code = nullptr;
        jit::BlockFn fn = nullptr;
        std::uint32_t tag = kCold;
        std::uint32_t requirements = 0; // high byte holds the instruction count
        std::uint64_t generation = 0;
        std::uint32_t words() const { return requirements >> 24; }
    };
    bool valid(Dispatch& slot, std::uint32_t physical) const;
    std::vector<std::uint64_t> generations_;
    std::vector<Dispatch> dispatch_{65536};
    void flush();
    void resolve(Dispatch& slot, std::uint32_t physical, bool full_ram);

    std::span<std::uint8_t> ram_;
    std::uint32_t min_words_;
    jit::BlockCache cache_;
    // At handoff, current/entry identify the last block executed. Its exit
    // tag is returned unconsumed so the C++ loop handles every slow exit.
    struct ChainState {
        jit::Context context{};
        std::uint64_t* generations = nullptr;
        Dispatch* slots = nullptr;
        Dispatch* current = nullptr;
        std::uint32_t entry = 0, total = 0, limit = 0, stop = 0, blocked = 0, mode = 0, last = 0;
        std::uint64_t links = 0, short_blocks = 0, direct_links = 0;
    } chain_;
    struct Dispatcher {
        std::uint32_t (*enter)(ChainState*) noexcept = nullptr;
        std::uintptr_t continuation = 0, direct = 0;
    };
    static Dispatcher make_dispatcher();
    Dispatcher dispatcher_ = make_dispatcher();
    std::uint64_t blocks_ = 0, short_blocks_ = 0, linked_blocks_ = 0, partial_stores_ = 0;
};

}  // namespace ezy::gc
