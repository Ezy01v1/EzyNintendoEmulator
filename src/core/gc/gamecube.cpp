#include "gc/gamecube.hpp"

#include <algorithm>

#include "gc/disc.hpp"
#include "gc/gx/draw_state.hpp"
#include "gc/gx/primitives.hpp"
#include "gc/gx/transform.hpp"
#include "gc/hle_boot.hpp"

namespace ezy::gc {

std::unique_ptr<GameCube> GameCube::create(const std::filesystem::path& path, std::unique_ptr<gx::Backend> backend) {
    auto disc = Disc::open(path);
    if (!disc) return nullptr;
    if (!backend) backend = gx::make_null_backend();
    return std::unique_ptr<GameCube>(new GameCube(std::move(disc), std::move(backend)));
}

GameCube::GameCube(std::unique_ptr<Disc> disc, std::unique_ptr<gx::Backend> backend)
    : backend_(std::move(backend)),
      disc_(std::move(disc)),
      cpu_(memory_),
      vi_(scheduler_, pi_),
      di_(scheduler_, pi_, memory_.mem1(), *disc_),
      si_(scheduler_, pi_),
      exi_(pi_, memory_.mem1()),
      ai_(scheduler_, pi_),
      dsp_(scheduler_, pi_, memory_.mem1(), ai_),
      gx_(pi_, memory_.mem1()) {
    // Register blocks: every block is mapped; an offset a device does not model throws.
    memory_.map_mmio(MmioBlock::Cp, &gx_.cp());
    memory_.map_mmio(MmioBlock::Pe, &gx_.pe());
    memory_.map_mmio(MmioBlock::Pi, &pi_);
    memory_.map_mmio(MmioBlock::Mi, &mi_);
    memory_.map_mmio(MmioBlock::Vi, &vi_);
    memory_.map_mmio(MmioBlock::Dsp, &dsp_);
    memory_.map_mmio(MmioBlock::Di, &di_);
    memory_.map_mmio(MmioBlock::Si, &si_);
    memory_.map_mmio(MmioBlock::Exi, &exi_);
    memory_.map_mmio(MmioBlock::Ai, &ai_);
    memory_.set_write_gather_pipe(&gx_);
    // The GX's EFB copies read and clear the backend's EFB, and its primitives draw into it:
    // XF on the CPU (gx::transform), then the triangles with the console's winding, culled
    // (gx::assemble), then the backend with the viewport, scissor and depth of the registers.
    // Textures and TEV are Tasks 4-5: until then every draw, textured or not and whatever the
    // TEV stages say, outputs colour channel 0 (the backend's pixel shader). That is a
    // temporary placeholder, not an emulation of them; a textured draw must not throw yet,
    // or MKDD would stop at its first one.
    gx_.set_backend(backend_.get());
    gx_.set_draw_sink([this](std::uint8_t primitive, std::uint8_t, std::vector<gx::LoadedVertex>&& vertices) {
        const gx::State& state = gx_.state();
        const gx::CullMode cull = gx::cull_mode(state);
        if (cull == gx::CullMode::All && primitive < static_cast<std::uint8_t>(gx::Primitive::Lines)) return;
        const std::vector<gx::ClipVertex> clip = gx::transform(state, vertices);
        const std::vector<gx::ClipVertex> triangles = gx::assemble(primitive, clip, cull);
        if (triangles.empty()) return;
        backend_->draw(gx::draw_state(state), triangles);
    });

    // Interrupt wiring: peripherals -> PI cause bits -> the Gekko's external interrupt line.
    pi_.set_line_sink([this](bool level) { cpu_.set_external_interrupt(level); });
    mi_.set_irq_sink([this](bool level) { pi_.set_cause(Pi::kMi, level); });
    pi_.set_fifo_reset_sink([this] { gx_.reset_pipe(); });

    hle_boot(cpu_, memory_, *disc_);
    hle_boot_gx(gx_.state());
}

GameCube::~GameCube() = default;

void GameCube::run_field() {
    const std::uint64_t fields_before = vi_.fields();
    while (vi_.fields() == fields_before) step();
}

void GameCube::step() {
    if (!pc_trace_.empty()) {
        pc_trace_[pc_trace_next_] = cpu_.pc();
        if (++pc_trace_next_ == pc_trace_.size()) pc_trace_next_ = 0;
        if (pc_trace_count_ < pc_trace_.size()) ++pc_trace_count_;
    }
    const int cycles = cpu_.step();
    ++instructions_;
    scheduler_.advance(static_cast<std::uint64_t>(cycles));
    // The time base ticks once per 12 CPU cycles; the decrementer follows it.
    cycle_remainder_ += static_cast<std::uint64_t>(cycles);
    if (cycle_remainder_ >= 12) {
        cpu_.advance_timebase(cycle_remainder_ / 12);
        cycle_remainder_ %= 12;
    }
    try {
        dispatch_events();
    } catch (const BusError& e) {
        throw BusError(e, cpu_.pc());  // an event handler's bus error gets the PC it happened at
    }
}

void GameCube::dispatch_events() {
    while (const auto due = scheduler_.pop_due()) {
        switch (due->type) {
            case EventType::ViLine:
                if (vi_.on_event(due->when)) gx_.end_field();
                break;
            case EventType::DiTransfer: di_.on_event(); break;
            case EventType::SiPoll: si_.on_event(due->when); break;
            case EventType::ArDma: dsp_.on_aram_dma_done(); break;
            case EventType::AiDmaStart: dsp_.on_ai_dma_start(); break;
            case EventType::AiDmaBlock: dsp_.on_ai_dma_block(due->when); break;
            case EventType::AiSample: ai_.on_event(); break;
            case EventType::Count: break;
        }
    }
}

void GameCube::set_pc_trace(std::size_t depth) {
    pc_trace_.assign(depth, 0);
    pc_trace_next_ = 0;
    pc_trace_count_ = 0;
}

std::vector<std::uint32_t> GameCube::recent_pcs() const {
    std::vector<std::uint32_t> pcs;
    pcs.reserve(pc_trace_count_);
    const std::size_t first = (pc_trace_next_ + pc_trace_.size() - pc_trace_count_) % std::max<std::size_t>(pc_trace_.size(), 1);
    for (std::size_t i = 0; i < pc_trace_count_; ++i) pcs.push_back(pc_trace_[(first + i) % pc_trace_.size()]);
    return pcs;
}

Image GameCube::xfb() const { return vi_.xfb_image(memory_.mem1()); }

Stats GameCube::stats() const {
    Stats s;
    s.instructions = instructions_;
    for (unsigned bit = 0; bit < Pi::kCauseCount; ++bit) s.interrupts[bit] = pi_.interrupts(bit);
    s.di_reads = di_.reads();
    s.dsp_mails = dsp_.mails_received();
    const GxCounters& gx = gx_.last_field();
    s.fifo_bytes_last_field = gx.fifo_bytes;
    s.gx_commands_last_field = gx.commands;
    s.gx_primitives_last_field = gx.primitives;
    s.gx_vertices_last_field = gx.vertices;
    s.fields = vi_.fields();
    return s;
}

}  // namespace ezy::gc
