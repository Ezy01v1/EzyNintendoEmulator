#include "n64/n64.hpp"

#include <algorithm>
#include <array>
#include <atomic>

#include "common/state.hpp"
#include "n64/cpu/vr4300_jit.hpp"
#include "n64/hle_boot.hpp"

namespace ezy::n64 {

namespace {

constexpr std::uint32_t kStateMagic = 0x364E5A45;  // "EZN6"
constexpr std::uint32_t kStateVersion = 15;          // bump whenever a serialize() changes
constexpr std::uint32_t kFirstStateVersion = 1;
constexpr std::size_t kPifRomSize = 1984;
// A field is at most this many instructions even if the VI is misprogrammed.
constexpr std::uint64_t kMaxFrameCycles = 93'750'000 / 10;

std::atomic<CpuMode> selected_cpu_mode{CpuMode::Interpreter};

}  // namespace

CpuMode default_cpu_mode() { return selected_cpu_mode.load(std::memory_order_relaxed); }
void set_default_cpu_mode(CpuMode mode) { selected_cpu_mode.store(mode, std::memory_order_relaxed); }

N64::N64(Cartridge cart, RdpMode mode, RspMode rsp_mode)
    : cart_(std::move(cart)), bus_(scheduler_, cart_, mode, rsp_mode), cpu_(bus_) {}

N64::~N64() = default;

bool N64::set_cpu_mode(CpuMode mode) {
    if (mode == CpuMode::Interpreter) {
        cpu_jit_.reset();
        return true;
    }
    if (cpu_jit_) return true;
#if EZY_JIT_AVAILABLE
    auto jit = std::make_unique<Vr4300Jit>(cpu_, bus_);
    if (!jit->available()) return false;  // its destructor gives the code watch back
    cpu_jit_ = std::move(jit);
    return true;
#else
    return false;
#endif
}

RdpMode N64::default_rdp_mode() { return ezy::n64::default_rdp_mode(); }
void N64::set_default_rdp_mode(RdpMode mode) { ezy::n64::set_default_rdp_mode(mode); }

std::unique_ptr<N64> N64::create(std::span<const std::uint8_t> rom, std::span<const std::uint8_t> pif_rom,
                                 RdpMode mode, RspMode rsp_mode) {
    auto cart = Cartridge::load(rom);
    if (!cart) return nullptr;
    std::unique_ptr<N64> n64(new N64(std::move(*cart), mode, rsp_mode));
    if (pif_rom.size() == kPifRomSize) {
        n64->bus_.set_pif_rom(pif_rom);
        n64->cpu_.set_pc(0xFFFFFFFFBFC00000ULL);  // Cop0 starts in its reset state (BEV, ERL)
    } else {
        hle_boot(n64->cpu_, n64->bus_, n64->cart_);
    }
    n64->set_cpu_mode(default_cpu_mode());  // after the boot's RAM writes: nothing compiled yet
    return n64;
}

namespace {
// The events whose handlers use only the event's time, never now(): they may run late, in order.
constexpr std::uint32_t kBatchable = Scheduler::bit(EventType::RspStep) | Scheduler::bit(EventType::RdpWord) |
                                     Scheduler::bit(EventType::SpDma);
}  // namespace

void N64::skip_idle_loop() {
    // Idle loop: jump over whole iterations up to just before the next event or Compare, so
    // everything happens at the same cycle as when stepping one instruction at a time.
    //
    // The RSP, RDP and SP DMA keep running meanwhile: their handlers only use the event
    // time, never now(), so they run in order up to that point; the first one that makes
    // the CPU take an interrupt stops the run, and the CPU continues from that cycle.
    if (cpu_.idle_loop_cycles()) {
        const std::uint64_t start = scheduler_.now();
        const std::uint64_t limit = std::min(start + cpu_.cycles_until_compare(), scheduler_.earliest_except(kBatchable));
        if (limit > start + 1) {
            std::uint64_t stop = limit - 1;  // the last cycle reached before the limit's step
            scheduler_.advance_to(stop);
            if (const auto interrupted = run_due_events(true)) {
                stop = std::max(*interrupted, start);
                scheduler_.rewind_to(stop);
                run_due_events(false);  // the rest due at that cycle still runs before the CPU's step
            }
            cpu_.skip_idle_cycles(stop - start);
        }
    }
}

void N64::step() {
    skip_idle_loop();
    // The JIT runs up to just before the next event (or Compare, which it watches itself),
    // so no event falls inside a block and every one still runs at its cycle.
    if (cpu_jit_) {
        const std::uint64_t now = scheduler_.now();
        std::uint64_t next = scheduler_.earliest_except(0), soft_budget = ~std::uint64_t{0};
        // The RSP takes a step every one or two cycles: with a lead, the CPU runs some blocks and
        // the RSP then catches up in one go. Anything the CPU does with its registers or memory
        // leaves the JIT, after which the RSP is up to date; only what it writes to RAM and its
        // interrupt can be seen late, by less than the lead and one block.
        if (cpu_lead_ != 0) {
            const std::uint64_t others = scheduler_.earliest_except(kBatchable);
            if (next < others) next = others, soft_budget = cpu_lead_;
        }
        const std::uint64_t budget = next > now ? next - now : 0;  // ~0 (nothing pending) included
        if (budget != 0) {
            // A throw from execute() (check mode or a failed RDP worker; both are fatal) skips the
            // scheduler advance below: what ran is retired in the CPU but not in time.
            const Vr4300Jit::Result r = cpu_jit_->execute(budget, soft_budget);
            if (r.instructions != 0) {
                scheduler_.advance(r.cycles);
                run_due_events(false);
                return;
            }
        }
    }
    step_cpu();
}

void N64::step_interpreted() {
    skip_idle_loop();
    step_cpu();
}

void N64::step_cpu() {
    scheduler_.advance(static_cast<std::uint64_t>(cpu_.step()));
    run_due_events(false);
}

// Runs every due event in order. With watch_interrupt, stops right after the first one
// that makes the CPU take an interrupt and returns its time.
std::optional<std::uint64_t> N64::run_due_events(bool watch_interrupt) {
    for (;;) {
        std::uint64_t when = 0;
        if (scheduler_.take_rsp_step(when)) {
            // Only the MI line can change while the RSP runs, so the CPU would take the
            // interrupt as soon as it rises if IP2 is enabled.
            const auto interrupted = bus_.rsp_run(when, watch_interrupt && cpu_.takes_ip2());
            scheduler_.settle_rsp();
            if (interrupted) return interrupted;
        }
        const auto due = scheduler_.pop_due();
        if (!due) return std::nullopt;
        bus_.handle_event(due->type, due->when);
        if (watch_interrupt && cpu_.interrupt_pending()) return due->when;
    }
}

void N64::run_frame() {
    const std::uint64_t limit = scheduler_.now() + kMaxFrameCycles;
    while (!bus_.vi().take_vblank() && scheduler_.now() < limit) step();
}

std::vector<std::uint8_t> N64::save_state() {
    bus_.drain_rdp(); // Drain before serializing even the scheduler and RAM.
    StateWriter writer;
    std::uint32_t magic = kStateMagic, version = kStateVersion, crc = cart_.crc32();
    writer(magic), writer(version), writer(crc);
    serialize(writer, version);
    return writer.take();
}

bool N64::load_state(std::span<const std::uint8_t> state) {
    StateReader header(state);
    std::uint32_t magic = 0, version = 0, crc = 0;
    header(magic), header(version), header(crc);
    if (header.failed() || magic != kStateMagic || version < kFirstStateVersion || version > kStateVersion ||
        crc != cart_.crc32()) return false;

    std::vector<std::uint8_t> previous = save_state();
    StateReader reader(state);
    reader(magic), reader(version), reader(crc);
    serialize(reader, version);
    // Bus::serialize rewrites RDRAM without telling the JIT: its compiled code may be stale.
    if (cpu_jit_) cpu_jit_->flush();
    if (reader.failed() || !reader.at_end()) {
        StateReader undo(previous);
        undo(magic), undo(version), undo(crc);
        serialize(undo, version);
        if (cpu_jit_) cpu_jit_->flush();
        return false;
    }
    return true;
}

}  // namespace ezy::n64
