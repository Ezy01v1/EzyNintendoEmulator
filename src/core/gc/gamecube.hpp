#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>
#include <unordered_map>

#include "gc/ai.hpp"
#include "gc/di.hpp"
#include "gc/dsp.hpp"
#include "gc/exi.hpp"
#include "gc/gekko/gekko.hpp"
#include "gc/gekko/known_code.hpp"
#include "gc/gx/backend.hpp"
#include "gc/gx/texture_cache.hpp"
#include "gc/gx_fifo.hpp"
#include "gc/memory.hpp"
#include "gc/mi.hpp"
#include "gc/pi.hpp"
#include "gc/scheduler.hpp"
#include "gc/si.hpp"
#include "gc/vi.hpp"
#include "gc/wii/hollywood.hpp"
#include "gc/wii/ios.hpp"

namespace ezy::gc {

class Disc;
class GekkoJit;
namespace gx { class DrawQueue; class DeferredCopies; }

// What the runner prints. stats() fills it from the peripherals. The graphics FIFO's counts
// are the last finished field's (run_field() returns as a field starts, so the field in
// progress has seen nothing yet; GxFifo::counters() has it); the rest count since the boot.
struct Stats {
    std::uint64_t instructions = 0;
    std::array<std::uint64_t, Pi::kCauseCount> interrupts{};  // rising edges per PI cause bit
    std::uint64_t di_reads = 0;               // DI Read commands (Di::reads())
    // The graphics FIFO in the last finished field (GxFifo::last_field()).
    std::uint64_t fifo_bytes_last_field = 0;  // written to the FIFO by the pipe
    std::array<std::uint64_t, kGxCommandCount> gx_commands_last_field{};  // by GxCommand
    std::uint64_t gx_primitives_last_field = 0;
    std::uint64_t gx_vertices_last_field = 0;
    std::uint64_t dsp_mails = 0;              // mails CPU->DSP (Dsp::mails_received())
    std::uint64_t fields = 0;
};

// Wall-clock time includes device work initiated by the guest instruction.
struct InstructionProfile {
    struct Sample {
        std::uint64_t calls = 0, instructions = 0, ns = 0;
        // Subset of the above that completed a 32-byte GX write-gather burst.
        std::uint64_t burst_calls = 0, burst_ns = 0;
    };
    std::unordered_map<std::uint64_t, Sample> interpreted; // PC in high half, instruction in low half
    Sample native, fallback, interrupt;
};

// The machine (design, "Runner y ezyemu"): the Gekko, MEM1, the scheduler and the
// peripherals, wired as the hardware is. With a Wii disc, that console: the same machine with a CPU
// and a memory half as fast again, MEM2, and IOS behind Hollywood (gc/wii). The devices' time is
// that of the GameCube's CPU in both.
class GameCube {
public:
    // Opens the disc, builds the machine and HLE-boots it. nullptr (reason on stderr) when
    // the disc cannot be opened; the HLE boot's std::runtime_error propagates. `backend` is the
    // graphics device the GX uses (the runner and ezyemu pass Direct3D 11's, from
    // ezy_gc_d3d11); nullptr gives gx::make_null_backend(), for tests that do not render.
    static std::unique_ptr<GameCube> create(const std::filesystem::path& disc,
                                            std::unique_ptr<gx::Backend> backend = nullptr);
    ~GameCube();
    GameCube(const GameCube&) = delete;
    GameCube& operator=(const GameCube&) = delete;

    // Runs until the VI starts the next field. Throws GekkoError/BusError as the CPU does;
    // the machine stays inspectable (cpu().pc() is the instruction that failed).
    void run_field();
    void run_profiled_field(InstructionProfile& profile);
    // One instruction (or the interrupt the Gekko takes instead) and the events it makes due.
    // The debugger uses this path even when run_field() runs native blocks.
    void step();
    void dispatch_events();
    bool set_cpu_jit(bool enabled);
    void set_threaded_gx(bool enabled);
    // Goes on without what is not modeled where it can (see Omissions), as a player wants, instead
    // of stopping there. Off at the start.
    void set_tolerant(bool enabled);
    // The date and time it is, in seconds since 2000 (Exi::host_rtc()), as the console's own menu
    // leaves it in the time base. Without it games are in January 2000. Before the game runs.
    void set_clock(std::uint32_t seconds_since_2000);
    [[nodiscard]] const Omissions* omissions() const { return omissions_.get(); }
    // EFB copies stay on the GPU until something touches their bytes in MEM1. False if this
    // system cannot do it.
    bool set_deferred_copies(bool enabled);
    [[nodiscard]] const gx::DeferredCopies* deferred_copies() const { return deferred_.get(); }
    [[nodiscard]] const GekkoJit* cpu_jit() const { return cpu_jit_.get(); }
    // For the time left before the next field is due (see GekkoJit::prepare). False if there is
    // nothing to do.
    bool prepare_code(std::chrono::steady_clock::time_point until);
    void set_known_code(std::vector<KnownBlock> blocks);
    [[nodiscard]] std::uint64_t jit_instructions() const { return jit_instructions_; }
    void set_idle_skip(bool enabled) { idle_skip_ = enabled; }
    [[nodiscard]] std::uint64_t idle_instructions() const { return idle_instructions_; }

    // Draws with the pictures of a texture pack: the folder of this game's (TexturePack::open). An
    // empty path: none. False if there are none there. Before the game runs.
    bool set_texture_pack(const std::filesystem::path& folder, gx::TexturePack::ReadPng read_png);
    [[nodiscard]] const gx::TexturePack* texture_pack() const { return texture_pack_.get(); }
    [[nodiscard]] const gx::TextureCache& textures() const { return texture_cache_; }
    void set_texture_seen(gx::TextureCache::Seen seen) { texture_cache_.set_seen(std::move(seen)); }

    // The picture the VI is showing: ARGB, the XFB's width (640 or less) and the frame's height
    // (see Vi::xfb_image).
    [[nodiscard]] Image xfb() const;
    // The same picture without leaving the GPU, or an empty one: then use xfb().
    [[nodiscard]] gx::SharedPicture shared_xfb() const;
    // Without waiting for it to be drawn, so that the game goes on: show it once picture_ready().
    [[nodiscard]] gx::SharedPicture coming_xfb() const;
    [[nodiscard]] bool picture_ready(const gx::SharedPicture& picture) const { return backend_->finished(picture.work); }
    [[nodiscard]] Stats stats() const;
    // Controller 1 (PadState is in gc/si.hpp; the SI's channel 0 reports it).
    void set_pad(const PadState& pad) { si_.set_pad(pad); }
    [[nodiscard]] const PadState& pad() const { return si_.pad(); }
    [[nodiscard]] bool pad_motor() const { return si_.motor(); }

    // The PC trace the runner prints when emulation stops: run_field() records the pc of every
    // instruction it steps, keeping the last `depth` (0, the default, turns it off).
    void set_pc_trace(std::size_t depth);
    // The recorded PCs, oldest first; the newest is the instruction stepped last (when a step
    // threw, the one that failed).
    [[nodiscard]] std::vector<std::uint32_t> recent_pcs() const;

    // Gekko cycles since the boot.
    [[nodiscard]] std::uint64_t cycles() const { return scheduler_.now(); }

    // Parts, for tests, the runner and the later tasks' peripherals.
    // Editing RAM through mem1() is safe between fields only.
    Memory& memory() {
        memory_shared_ = true;
        return memory_;
    }
    Gekko& cpu() { return cpu_; }
    Scheduler& scheduler() { return scheduler_; }
    Pi& pi() { return pi_; }
    Vi& vi() { return vi_; }
    Di& di() { return di_; }
    Si& si() { return si_; }
    Exi& exi() { return exi_; }
    Ai& ai() { return ai_; }
    Dsp& dsp() { return dsp_; }
    GxFifo& gx() {
        gx_.sync();
        return gx_;
    }
    gx::Backend& backend() { return *backend_; }
    Disc& disc() { return *disc_; }
    [[nodiscard]] bool wii() const { return ios_ != nullptr; }
    // Of a Wii; nullptr on a GameCube.
    [[nodiscard]] wii::Ios* ios() { return ios_.get(); }

private:
    GameCube(std::unique_ptr<Disc> disc, std::unique_ptr<gx::Backend> backend);
    template<bool Profile> void execute_field(InstructionProfile* profile);
    void end_field();
    void record_pc(std::uint32_t pc);
    void dispatch_due_events();
    void retire(std::uint32_t cycles);
    // How many of the CPU's cycles pass until the scheduler has advanced `ticks`.
    [[nodiscard]] std::uint64_t cycles_for(std::uint64_t ticks) const;
    [[nodiscard]] std::uint64_t cycles_until_interrupt() const;
    [[nodiscard]] bool worth_native(std::uint32_t pc, std::uint32_t before);
    std::uint32_t run_jit_block(std::uint32_t& last);
    void skip_idle_loop();
    // Longer loops that wait, through any number of functions: see prove_idle().
    void skip_waiting();
    [[nodiscard]] bool prove_idle(std::int64_t& looks);
    [[nodiscard]] gx::DrawState prepare_draw();
    void draw_now(std::span<const gx::PrimitiveRange> ranges, std::vector<gx::LoadedVertex>& vertices, gx::CullMode cull);
    void queue_batch(const gx::RawBatch& batch, bool in_mem1);
    [[nodiscard]] bool try_queue(const gx::RawBatch& batch, gx::CullMode cull, bool in_mem1);

    std::unique_ptr<Omissions> omissions_;  // before all that points at it
    std::unique_ptr<gx::Backend> backend_;  // before gx_, which points at it
    std::unique_ptr<gx::TexturePack> texture_pack_;  // it uses the backend, and the cache uses it
    gx::TextureCache texture_cache_;
    std::unique_ptr<Disc> disc_;
    Memory memory_;
    bool memory_shared_ = false;  // memory() was called
    Gekko cpu_;
    Scheduler scheduler_;
    Pi pi_;
    Mi mi_;
    Vi vi_;
    Di di_;
    Si si_;
    Exi exi_;
    Ai ai_;
    Dsp dsp_;  // after ai_: its AI DMA plays at the AI's rate
    std::unique_ptr<wii::Hollywood> hollywood_;
    std::unique_ptr<wii::Ios> ios_;
    std::uint32_t tick_remainder_ = 0;  // on the Wii, thirds of a tick of the scheduler
    std::unique_ptr<GekkoJit> cpu_jit_;
    std::uint64_t jit_instructions_ = 0;
    bool idle_skip_ = false;
    std::uint64_t idle_instructions_ = 0;
    // How many cycles one trip takes of the loop the Gekko is in, which changes nothing at all; 0: none
    // is known, or something has happened since that can end it.
    std::uint32_t waiting_trip_ = 0;
    bool event_passed_ = false;            // since the last look for such a loop
    // Instructions that looking for them may still take in the interpreter: at a place not known to
    // be in one, each field gives a few; at the others, what was skipped pays for it.
    std::int64_t looks_left_ = 0, looks_earned_ = 0;
    std::vector<std::uint8_t> waits_;      // by code address / 64: how much a loop there deserves a look
    MemoryWatch watch_;
    GxFifo gx_;
    // The draw state of the last batch, and what it was made from.
    std::shared_ptr<const gx::DrawState> last_draw_;
    std::uint64_t last_draw_version_ = 0, last_draw_epoch_ = 0;
    std::unique_ptr<gx::DrawQueue> draws_;
    std::unique_ptr<gx::DeferredCopies> deferred_;  // last: it uses draws_, the backend and MEM1
    std::uint64_t instructions_ = 0;
    std::uint64_t cycle_remainder_ = 0;  // CPU cycles not yet a whole time base tick
    std::vector<std::uint32_t> pc_trace_;  // a ring of set_pc_trace()'s depth
    std::size_t pc_trace_next_ = 0;        // where the next pc goes
    std::size_t pc_trace_count_ = 0;       // how many entries are filled (up to the depth)
};

}  // namespace ezy::gc
