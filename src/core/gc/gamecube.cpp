#include "gc/gamecube.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <utility>

#include "gc/disc.hpp"
#include "gc/gekko/gekko_jit.hpp"
#include "gc/gekko/gekko_ops.hpp"
#include "gc/gx/deferred_copies.hpp"
#include "gc/gx/draw_state.hpp"
#include "gc/gx/draw_queue.hpp"
#include "gc/gx/primitives.hpp"
#include "gc/gx/transform.hpp"
#include "gc/hle_boot.hpp"
#include "gc/wii/wii_boot.hpp"

namespace ezy::gc {

namespace {
// Of the looks for waiting loops (see prove_idle).
constexpr std::uint32_t kLongestTrip = 6000, kWaitShift = 6;
// An instruction takes the interpreter as long as native code takes so many.
constexpr std::int64_t kInterpreterCost = 12;
constexpr std::int64_t kLooksPerField = 1500, kMostLooks = 60'000;
}  // namespace

std::unique_ptr<GameCube> GameCube::create(const std::filesystem::path& path, std::unique_ptr<gx::Backend> backend) {
    auto disc = Disc::open(path);
    if (!disc) return nullptr;
    if (!backend) backend = gx::make_null_backend();
    return std::unique_ptr<GameCube>(new GameCube(std::move(disc), std::move(backend)));
}

GameCube::GameCube(std::unique_ptr<Disc> disc, std::unique_ptr<gx::Backend> backend)
    : backend_(std::move(backend)),
      texture_cache_(*backend_),
      disc_(std::move(disc)),
      memory_(disc_->wii()),
      cpu_(memory_, memory_.mem1()),
      vi_(scheduler_, pi_),
      di_(scheduler_, pi_, memory_.mem1(), *disc_),
      si_(scheduler_, pi_),
      exi_(scheduler_, pi_, memory_.mem1()),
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
    memory_.set_efb(&gx_.efb());
    // The GX's EFB copies read and clear the backend's EFB, and its primitives draw into it:
    // XF on the CPU (gx::transform), then the triangles with the console's winding, culled
    // (gx::assemble), then the backend with the draw state of the registers (viewport,
    // scissor, depth, blend, the TEV's pixel shader key and constants) and the textures the TEV
    // stages sample.
    gx_.set_backend(backend_.get());
    gx_.set_batch_sink([this](std::span<const gx::PrimitiveRange> ranges, std::vector<gx::LoadedVertex>& vertices) {
        const gx::State& state = gx_.state();
        const gx::CullMode cull = gx::cull_mode(state);
        if (cull == gx::CullMode::All && ranges.front().primitive < static_cast<std::uint8_t>(gx::Primitive::Lines)) return;
        if (draws_) {
            // Texture data and XF must be latched before the Gekko can resume.
            try {
                auto draw = prepare_draw();
                draws_->push(state, draw, cull, ranges, vertices);
                return;
            } catch (const gx::GxError&) {
                // An invalid texture can be harmless on a fully culled primitive.
                // Re-evaluate in the normal order, after all earlier draws.
                draws_->drain();
            }
        }
        draw_now(ranges, vertices, cull);
    });

    // Interrupt wiring: peripherals -> PI cause bits -> the Gekko's external interrupt line.
    pi_.set_line_sink([this](bool level) {
        cpu_.set_external_interrupt(level);
        waiting_trip_ = 0;
    });
    mi_.set_irq_sink([this](bool level) { pi_.set_cause(Pi::kMi, level); });
    gx_.set_clock([this] { return scheduler_.now(); });
    pi_.set_fifo_reset_sink([this] { gx_.reset_pipe(); });

    if (disc_->wii()) {
        hollywood_ = std::make_unique<wii::Hollywood>(pi_);
        ios_ = std::make_unique<wii::Ios>(scheduler_, *hollywood_, memory_.mem1(), *disc_);
        memory_.map_mmio(MmioBlock::Ipc, hollywood_.get());
        pi_.set_wii();
        wii::wii_boot(cpu_, memory_, *disc_, {.seconds_since_2000 = Exi::host_rtc()});
    } else {
        hle_boot(cpu_, memory_, *disc_);
    }
    hle_boot_gx(gx_.state());
}

gx::DrawState GameCube::prepare_draw() {
    const auto& state = gx_.state();
    auto draw = [&] {
        gx::ScopedTimer timer(backend_->profile, &gx::Profile::draw_state);
        return gx::draw_state(state);
    }();
    gx::ScopedTimer timer(backend_->profile, &gx::Profile::textures);
    texture_cache_.bind_draw_textures(state, draw, gx_.mem1_epoch());
    return draw;
}

void GameCube::draw_now(std::span<const gx::PrimitiveRange> ranges, std::vector<gx::LoadedVertex>& vertices, gx::CullMode cull) {
    const auto measure = [this](auto stage, auto work) {
        gx::ScopedTimer timer(backend_->profile, stage);
        return work();
    };
    auto clip = measure(&gx::Profile::transform, [&] { return gx::transform(gx_.state(), vertices); });
    auto triangles = measure(&gx::Profile::assemble, [&] {
        std::vector<gx::PrimitiveRange> parts(ranges.begin(), ranges.end());
        if (gx::widen(gx::line_style(gx_.state()), parts, clip)) cull = gx::CullMode::None;
        return gx::assemble_batch(parts, clip, cull);
    });
    if (triangles.empty()) return;
    const auto draw = prepare_draw();
    gx::stretch_depth(draw, triangles);
    measure(&gx::Profile::draw, [&] { backend_->draw(draw, triangles); });
}

// The batch sink's work with the vertices still to be decoded.
void GameCube::queue_batch(const gx::RawBatch& batch, bool in_mem1) {
    auto& state = gx_.state();
    const gx::CullMode cull = gx::cull_mode(state);
    const auto primitive = static_cast<gx::Primitive>((batch.commands[0] & 0x78) >> 3);
    // For later draws without normals, also if nothing of this one is drawn.
    gx::take_last_normal(batch, state, state.mem1());
    if (cull == gx::CullMode::All && primitive < gx::Primitive::Lines) return;
    if (try_queue(batch, cull, in_mem1)) return;
    draws_->drain();
    std::vector<gx::PrimitiveRange> ranges;
    std::vector<gx::LoadedVertex> vertices;
    gx::load_batch(batch, state, state.mem1(), ranges, vertices);
    draw_now(ranges, vertices, cull);
}

// False if the draw state is invalid. That can be harmless on a fully culled primitive: it has
// to be evaluated again in the normal order, after all earlier draws.
bool GameCube::try_queue(const gx::RawBatch& batch, gx::CullMode cull, bool in_mem1) {
    try {
        // Texture data and XF must be latched before the Gekko can resume.
        // They change with the registers, and with MEM1: a new epoch.
        const auto version = gx_.state().version(), epoch = gx_.mem1_epoch();
        if (!last_draw_ || last_draw_version_ != version || last_draw_epoch_ != epoch) {
            last_draw_.reset();
            last_draw_ = std::make_shared<const gx::DrawState>(prepare_draw());
            last_draw_version_ = version;
            last_draw_epoch_ = epoch;
        }
        draws_->push(gx_.state(), last_draw_, cull, batch, in_mem1);
        return true;
    } catch (const gx::GxError&) {
        return false;
    }
}

GameCube::~GameCube() {
    // What is left uses the backend without its queue.
    try {
        set_threaded_gx(false);
    } catch (...) {
        gx_.stop_thread();
        backend_->set_queue({});  // the drawing thread had failed
        draws_.reset();
    }
}

void GameCube::set_clock(std::uint32_t seconds_since_2000) {
    const std::uint64_t time = std::uint64_t{seconds_since_2000} * (wii() ? 60'750'000 : 40'500'000);
    cpu_.set_spr(spr::kTbuWrite, static_cast<std::uint32_t>(time >> 32));
    cpu_.set_spr(spr::kTblWrite, static_cast<std::uint32_t>(time));
    memory_.write64(0x30D8, 0);  // the SDK adds this to it for the system's time
}

void GameCube::set_tolerant(bool enabled) {
    const bool threaded = draws_ != nullptr;
    set_threaded_gx(false);
    omissions_ = enabled ? std::make_unique<Omissions>() : nullptr;
    memory_.set_omissions(omissions_.get());
    gx_.set_omissions(omissions_.get());
    if (ios_) ios_->set_omissions(omissions_.get());
    set_threaded_gx(threaded);
}

void GameCube::set_threaded_gx(bool enabled) {
    last_draw_.reset();
    if (enabled && !draws_) {
        draws_ = std::make_unique<gx::DrawQueue>(*backend_, memory_.mem1_alias(), 2, omissions_.get());
        if (!memory_.mem1_alias().empty()) {
            gx_.set_raw_sink({[this](const gx::RawBatch& batch, bool in_mem1) { queue_batch(batch, in_mem1); },
                              [this] { draws_->wait_loaded(); }});
            gx_.start_thread(memory_.mem1_alias());
        }
        if (backend_->queues_calls()) {
            backend_->set_queue({[this](gx::Backend::Work work) { return draws_->push(std::move(work)); },
                                 [this](std::uint64_t number) { draws_->wait(number); },
                                 [this](std::uint64_t number) { return draws_->finished(number); }});
        } else {
            gx_.set_draw_fence([this] { draws_->drain(); });
            texture_cache_.set_draw_fence([this] { draws_->drain(); });
        }
    } else if (!enabled && draws_) {
        gx_.sync();
        gx_.stop_thread();
        draws_->drain();
        gx_.set_raw_sink({});
        gx_.set_draw_fence({});
        texture_cache_.set_draw_fence({});
        backend_->set_queue({});
        draws_.reset();
    }
}

bool GameCube::set_texture_pack(const std::filesystem::path& folder, gx::TexturePack::ReadPng read_png) {
    texture_cache_.set_pack(nullptr);
    texture_pack_.reset();
    if (folder.empty()) return false;
    texture_pack_ = gx::TexturePack::open(folder, [this](const gx::PackPicture& picture) { return backend_->make_pack_texture(picture); },
                                          std::move(read_png), backend_->pack_budget());
    texture_cache_.set_pack(texture_pack_.get());
    return texture_pack_ != nullptr;
}

bool GameCube::set_deferred_copies(bool enabled) {
    last_draw_.reset();
    if (enabled && !gx::DeferredCopies::available()) return false;
    if (enabled && !deferred_) {
        deferred_ = std::make_unique<gx::DeferredCopies>(*backend_, memory_.mem1(), memory_.mem1_alias());
        deferred_->allow_late(wii());  // many of its games keep small copies among busy data
        gx_.set_deferred_copies(deferred_.get());
        texture_cache_.set_resident([this](std::uint32_t address, gx::TextureFormat format, int width, int height,
                                           unsigned levels) {
            return deferred_->texture(address, format, width, height, levels);
        });
        texture_cache_.set_overlay({[this](std::uint32_t address, gx::TextureFormat format, int width, int height) {
                                        return deferred_->can_overlay(address, format, width, height);
                                    },
                                    [this](std::uint32_t address, gx::TextureFormat format, int width, int height,
                                           gx::TextureHandle base, std::uint64_t version) {
                                        return deferred_->overlay(address, format, width, height, base, version);
                                    }});
        texture_cache_.set_before_read([this](std::uint32_t at, std::size_t bytes) { deferred_->prepare_access(at, bytes); });
    } else if (!enabled && deferred_) {
        deferred_->resolve_all();
        gx_.set_deferred_copies(nullptr);
        texture_cache_.set_resident({});
        texture_cache_.set_overlay({});
        texture_cache_.set_before_read({});
        deferred_.reset();
    }
    return true;
}

void GameCube::run_field() {
    execute_field<false>(nullptr);
    end_field();
}

void GameCube::run_profiled_field(InstructionProfile& profile) {
    execute_field<true>(&profile);
    end_field();
}

void GameCube::end_field() {
    gx_.sync();
    // Draws can go on into the next field if the backend keeps the order. The profile has to
    // hold whole fields, though.
    if (draws_ && (!backend_->queues_calls() || backend_->profile.enabled)) draws_->drain();
    if (draws_ && memory_shared_) draws_->wait_loaded();
    if (deferred_) deferred_->end_field();
}

template<bool Profile>
void GameCube::execute_field(InstructionProfile* profile) {
    using Clock = std::chrono::steady_clock;
    const auto elapsed = [](Clock::time_point start) {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now() - start).count());
    };
    // Whoever has asked for the memory may have edited RAM directly between fields.
    if (cpu_jit_ && memory_shared_) cpu_jit_->recheck_code();
    looks_left_ = std::min<std::int64_t>(2 * kLongestTrip, looks_left_ + kLooksPerField);
    waiting_trip_ = 0;  // whoever runs the machine may have changed something between fields
    const std::uint64_t fields_before = vi_.fields();
    if constexpr (!Profile) {
        if (!cpu_jit_ && !idle_skip_) {
            while (vi_.fields() == fields_before) step();
            return;
        }
    }
    std::uint32_t last = cpu_.pc();
    while (vi_.fields() == fields_before) {
        const auto before = std::exchange(last, cpu_.pc());
        if constexpr (!Profile) {
            if (!cpu_jit_ || !worth_native(last, before) || !run_jit_block(last)) {
                step();
            } else if (cpu_jit_->interpret_next() && vi_.fields() == fields_before) {
                last = cpu_.pc();
                step();
            }
        } else {
            std::uint32_t count = 0;
            if (cpu_jit_ && worth_native(last, before)) {
                const auto begin = Clock::now();
                count = run_jit_block(last);
                auto& sample = count ? profile->native : profile->fallback;
                sample.ns += elapsed(begin);
                ++sample.calls;
                sample.instructions += count;
            }
            if (!count) {
                const auto& s = cpu_.state();
                const bool pending = (s.msr & Gekko::kMsrEe) && (s.external_interrupt || s.decrementer_pending);
                const auto addr = cpu_.translate(last, true, false);
                // Never perform an extra fetch from a device to collect a profile.
                const bool in_ram = !pending && addr && is_ram(*addr, 4, memory_.mem1().size());
                const auto word = in_ram ? memory_.read32(*addr) : 0u;
                const auto fifo_before = gx_.counters().fifo_bytes;
                const auto begin = Clock::now();
                step();
                const auto ns = elapsed(begin);
                auto& sample = in_ram ? profile->interpreted[(std::uint64_t{last} << 32) | word]
                                      : profile->interrupt;
                ++sample.calls;
                ++sample.instructions;
                sample.ns += ns;
                // A VI event during step() moves the completed counters to last_field().
                const auto& counters = vi_.fields() == fields_before ? gx_.counters() : gx_.last_field();
                if (counters.fifo_bytes > fifo_before) {
                    ++sample.burst_calls;
                    sample.burst_ns += ns;
                }
            }
        }
        gx_.poll(scheduler_.now());
        if (idle_skip_ && last - 8u == cpu_.pc() && vi_.fields() == fields_before) skip_idle_loop();
        if constexpr (!Profile) {
            if (event_passed_ && idle_skip_ && cpu_jit_ && pc_trace_.empty() && vi_.fields() == fields_before) skip_waiting();
        }
    }
}

namespace {
bool same_but_time(const GekkoState& a, const GekkoState& b) {
    return a.pc == b.pc && a.npc == b.npc && a.gpr == b.gpr && std::memcmp(a.fpr.data(), b.fpr.data(), sizeof a.fpr) == 0 &&
           a.fpscr == b.fpscr && a.cr == b.cr && a.xer == b.xer && a.lr == b.lr && a.ctr == b.ctr && a.msr == b.msr &&
           a.srr0 == b.srr0 && a.srr1 == b.srr1 && a.dar == b.dar && a.dsisr == b.dsisr && a.sprg == b.sprg && a.ibat == b.ibat &&
           a.dbat == b.dbat && a.gqr == b.gqr && a.sr == b.sr && a.sdr1 == b.sdr1 && a.hid0 == b.hid0 && a.hid1 == b.hid1 &&
           a.hid2 == b.hid2 && a.hid4 == b.hid4 && a.wpar == b.wpar && a.dmau == b.dmau && a.dmal == b.dmal && a.l2cr == b.l2cr &&
           a.perf_monitor == b.perf_monitor && a.reservation == b.reservation && a.reservation_address == b.reservation_address &&
           a.ibat4 == b.ibat4 && a.dbat4 == b.dbat4;
}

// Reads or writes the time, or does what a second time could do otherwise.
bool depends_on_time(std::uint32_t word) {
    if (word >> 26 != 31) return false;
    const auto xo = word >> 1 & 0x3FF, spr = (word >> 16 & 31) | (word >> 6 & 0x3E0);
    if (xo == 371) return true;                    // mftb
    if (xo == 339 || xo == 467) return spr == 22 || (spr >= 268 && spr <= 287) || spr >= 936;  // the decrementer, the time base, counters, DMA
    return xo == 982 || xo == 470;                 // icbi, dcbi
}
}  // namespace

// Runs one trip of the loop the Gekko may be in, in the interpreter, as it would have run anyway.
// If the machine is then exactly as before, without having asked any device or the time, so it will
// be after every other trip, until an event: nothing else changes what the loop looks at.
bool GameCube::prove_idle(std::int64_t& looks) {
    const auto start = cpu_.state();
    struct Watched {
        GameCube& gc;
        explicit Watched(GameCube& g) : gc(g) {
            gc.watch_.begin();
            gc.memory_.set_watch(&gc.watch_);
            gc.cpu_.set_fastmem({});
        }
        ~Watched() {
            gc.memory_.set_watch(nullptr);
            gc.cpu_.set_fastmem(gc.memory_.mem1());
        }
    } watched(*this);
    std::array<std::uint32_t, 64> places{};
    std::size_t known = 0;
    const auto& state = cpu_.state();
    for (std::uint32_t n = 1; n <= kLongestTrip; ++n) {
        --looks;
        if (cycles_until_interrupt() <= 1) return false;
        const auto at = state.pc - 0x80000000u;
        if (!is_ram(at, 4, memory_.mem1().size()) || !(state.msr & Gekko::kMsrIr)) return false;
        if (depends_on_time(memory_.read32(at))) return false;
        const auto place = at >> kWaitShift;
        if (known < places.size() && std::find(places.begin(), places.begin() + static_cast<std::ptrdiff_t>(known), place) == places.begin() + static_cast<std::ptrdiff_t>(known))
            places[known++] = place;
        step();
        if (watch_.devices() || event_passed_) return false;
        if (state.pc != start.pc || !same_but_time(state, start)) continue;
        if (!watch_.restored()) return false;
        waiting_trip_ = n;
        for (std::size_t i = 0; i < known; ++i) waits_[places[i]] = 4;
        return true;
    }
    return false;
}

void GameCube::skip_waiting() {
    event_passed_ = false;
    const auto& state = cpu_.state();
    if (state.external_interrupt || state.decrementer_pending) {
        waiting_trip_ = 0;
        return;
    }
    const auto at = state.pc - 0x80000000u;
    if (!is_ram(at, 4, memory_.mem1().size())) return;
    if (!waiting_trip_) {
        if (waits_.empty()) waits_.resize(memory_.mem1().size() >> kWaitShift);
        auto& worth = waits_[at >> kWaitShift];
        // Where no loop has been found, a look now and then.
        auto& looks = worth ? looks_earned_ : looks_left_;
        if (looks < (worth ? 0 : kLongestTrip)) return;
        const bool proven = prove_idle(looks);
        event_passed_ = false;
        if (!proven) {
            if (worth && !--worth) looks_earned_ = std::max<std::int64_t>(looks_earned_, 0);
            return;
        }
        // The GX can be what is waited for, and a copy of its can change what the loop looks at.
        if (!gx_.idle()) {
            gx_.finish_reading();
            waiting_trip_ = 0;
            event_passed_ = true;
            return;
        }
    }
    const auto limit = cycles_until_interrupt();
    if (limit <= waiting_trip_) return;
    const auto cycles = static_cast<std::uint32_t>(std::min<std::uint64_t>((limit - 1) / waiting_trip_, 8'000'000 / waiting_trip_) * waiting_trip_);
    looks_earned_ = std::min(kMostLooks, looks_earned_ + cycles / kInterpreterCost);
    idle_instructions_ += cycles;
    instructions_ += cycles;
    retire(cycles);
}

void GameCube::step() {
    if (!pc_trace_.empty()) record_pc(cpu_.pc());
    const int cycles = cpu_.step();
    ++instructions_;
    retire(static_cast<std::uint32_t>(cycles));
}

bool GameCube::set_cpu_jit(bool enabled) {
    if (enabled && !GekkoJit::available()) return false;
    if (enabled && !cpu_jit_) cpu_jit_ = std::make_unique<GekkoJit>(memory_.mem1(), 1, true);
    const auto writes = enabled ? cpu_jit_->writes() : Mem1Writes{};
    memory_.set_mem1_writes(writes);
    di_.set_mem1_writes(writes);
    dsp_.set_mem1_writes(writes);
    exi_.set_mem1_writes(writes);
    if (ios_) ios_->set_mem1_writes(writes);
    gx_.set_mem1_writes(writes);
    texture_cache_.set_mem1_writes(writes);
    cpu_.set_fastmem(enabled ? memory_.mem1() : std::span<std::uint8_t>{});
    if (!enabled) cpu_jit_.reset();
    return true;
}

bool GameCube::prepare_code(std::chrono::steady_clock::time_point until) { return cpu_jit_ && cpu_jit_->prepare(until); }

void GameCube::set_known_code(std::vector<KnownBlock> blocks) {
    if (cpu_jit_) cpu_jit_->set_known_code(std::move(blocks));
}

std::uint64_t GameCube::cycles_for(std::uint64_t ticks) const {
    if (!ios_ || ticks == 0) return ticks;
    constexpr std::uint64_t kFar = 1ull << 40;
    return (std::min(ticks, kFar) * 3 - tick_remainder_ + 1) / 2;
}

std::uint64_t GameCube::cycles_until_interrupt() const {
    const auto event = cycles_for(std::min(scheduler_.cycles_until_event(), gx_.cycles_until_owed(scheduler_.now())));
    const auto& state = cpu_.state();
    if ((state.msr & Gekko::kMsrEe) != 0 && (state.external_interrupt || state.decrementer_pending)) return 0;
    // Also with interrupts off: native code can switch them on.
    if ((state.dec & 0x80000000u) != 0) return event;
    const auto decrementer_cycles = (std::uint64_t{state.dec} + 1u) * 12u - cycle_remainder_;
    return std::min(event, decrementer_cycles);
}

// A block that starts at `pc`, after the instruction at `before`, is worth compiling if the code
// comes there often other than from the middle of another block: the instructions around an
// event run one by one, and so does everything until it is hot.
bool GameCube::worth_native(std::uint32_t pc, std::uint32_t before) {
    constexpr std::uint64_t kLongestBlock = 64;
    const bool inside = pc == before + 4 && !cpu_jit_->interpreted(before);
    if (cpu_jit_->hot(pc) || cpu_jit_->translated(pc)) return true;
    return !inside && cycles_until_interrupt() >= kLongestBlock && cpu_jit_->ready(pc);
}

std::uint32_t GameCube::run_jit_block(std::uint32_t& last) {
    const auto limit = cycles_until_interrupt();
    std::uint32_t count;
    if (pc_trace_.empty()) {
        count = cpu_jit_->run_chain(cpu_, limit, last, static_cast<std::uint32_t>(cycle_remainder_));
    } else {
        const auto pc = cpu_.pc();
        count = cpu_jit_->run(cpu_, limit, static_cast<std::uint32_t>(cycle_remainder_));
        if (!count) cpu_jit_->cool(pc);
        for (std::uint32_t i = 0; i < count; ++i) {
            last = pc + i * 4u;
            record_pc(last);
        }
    }
    if (count != 0) {
        jit_instructions_ += count;
        instructions_ += count;
        retire(count);
    }
    cpu_jit_->check(cpu_);
    return count;
}

void GameCube::skip_idle_loop() {
    // The guest has just branched back to a three-instruction polling loop. Each whole trip
    // leaves PC, NPC, r0 and CR unchanged if the aligned, side-effect-free MEM1 word is still zero.
    const auto& state = cpu_.state();
    const auto expected_cr0 = (2u | (state.xer >> 31)) << 28;
    if (state.gpr[0] != 0 || (state.cr & 0xF0000000u) != expected_cr0 || state.npc != state.pc) return;

    const auto code = cpu_.translate(state.pc, true, false);
    const auto ram_size = memory_.mem1().size();
    // The three instruction fetches must share one BAT mapping and live in ordinary RAM.
    if (!code || (*code & 3u) != 0 || (*code & 0xFFFu) > 0xFF4u ||
        !is_ram(*code, 12, ram_size)) return;
    const auto load = memory_.read32(*code);
    if ((load & 0xFFE00000u) != 0x80000000u || (memory_.read32(*code + 4u) & ~0x04000000u) != 0x28000000u ||
        memory_.read32(*code + 8u) != 0x4182FFF8u) return;  // lwz r0,d(rA); cmplwi (cmpwi) r0,0; beq -8
    const auto poll = cpu_.translate(ea_d(cpu_, load), false, false);
    if (!poll || (*poll & 3u) != 0 || !is_ram(*poll, 4, ram_size) ||
        memory_.read32(*poll) != 0) return;

    gx_.finish_reading();  // the interrupt it brings may be the one waited for
    // Leave the boundary instruction to step(), so events and interrupts keep their normal
    // ordering. The bound also keeps arithmetic and the decrementer's bulk update in range.
    constexpr std::uint64_t max_cycles = 8'108'100;
    const auto limit = std::min(max_cycles, cycles_until_interrupt());
    if (limit <= 3) return;
    const auto cycles = static_cast<std::uint32_t>((limit - 1) / 3 * 3);
    if (!pc_trace_.empty()) {
        const auto keep = static_cast<std::uint32_t>(std::min<std::size_t>(cycles, pc_trace_.size()));
        for (std::uint32_t i = cycles - keep; i < cycles; ++i)
            record_pc(state.pc + (i % 3u) * 4u);
    }
    idle_instructions_ += cycles;
    instructions_ += cycles;
    retire(cycles);
}

void GameCube::record_pc(std::uint32_t pc) {
    pc_trace_[pc_trace_next_] = pc;
    if (++pc_trace_next_ == pc_trace_.size()) pc_trace_next_ = 0;
    if (pc_trace_count_ < pc_trace_.size()) ++pc_trace_count_;
}

void GameCube::retire(std::uint32_t cycles) {
    if (ios_) {  // 729 MHz against 486
        const auto thirds = std::uint64_t{cycles} * 2 + tick_remainder_;
        scheduler_.advance(thirds / 3);
        tick_remainder_ = static_cast<std::uint32_t>(thirds % 3);
    } else {
        scheduler_.advance(cycles);
    }
    // The time base ticks once per 12 CPU cycles; the decrementer follows it.
    cycle_remainder_ += cycles;
    if (cycle_remainder_ >= 12) {
        cpu_.advance_timebase(cycle_remainder_ / 12);
        cycle_remainder_ %= 12;
        if (cpu_.state().decrementer_pending) waiting_trip_ = 0;
    }
    if (scheduler_.may_have_due()) dispatch_due_events();
}

// Keep exception handling off the per-instruction path so retire can be inlined.
void GameCube::dispatch_due_events() {
    try {
        dispatch_events();
    } catch (const BusError& e) {
        throw BusError(e, cpu_.pc());
    }
}

void GameCube::dispatch_events() {
    event_passed_ = true;
    while (const auto due = scheduler_.pop_due()) {
        // The others write to memory, or can.
        if (due->type != EventType::ViLine && due->type != EventType::SiPoll && due->type != EventType::AiDmaBlock &&
            due->type != EventType::AiSample) waiting_trip_ = 0;
        switch (due->type) {
            case EventType::ViLine:
                if (vi_.on_event(due->when)) {
                    gx_.sync();
                    gx_.end_field();
                }
                break;
            case EventType::DiTransfer: di_.on_event(); break;
            case EventType::SiPoll: si_.on_event(due->when); break;
            case EventType::ArDma: dsp_.on_aram_dma_done(); break;
            case EventType::AiDmaStart: dsp_.on_ai_dma_start(); break;
            case EventType::AiDmaBlock: dsp_.on_ai_dma_block(due->when); break;
            case EventType::AiSample: ai_.on_event(); break;
            case EventType::DspMail: dsp_.on_mail_due(); break;
            case EventType::CardDone: exi_.on_card_done(); break;
            case EventType::CardDma: exi_.on_card_dma_done(); break;
            case EventType::Ios: ios_->on_event(); break;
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

Image GameCube::xfb() const {
    if (deferred_) {
        // Both fields of the largest picture: 640 pixels, 576 lines, any line stride.
        for (const auto at : {vi_.xfb_top(), vi_.xfb_bottom()}) deferred_->prepare_access(at, 255 * 32 * 576);
    }
    return vi_.xfb_image(memory_.mem1());
}

gx::SharedPicture GameCube::shared_xfb() const {
    const auto picture = coming_xfb();
    backend_->finish(picture.work);
    return picture;
}

gx::SharedPicture GameCube::coming_xfb() const {
    if (!deferred_) return {};
    const auto scan = vi_.scanout();
    return scan.height ? deferred_->show(scan.address, scan.stride, scan.width, scan.height) : gx::SharedPicture{};
}

Stats GameCube::stats() const {
    Stats s;
    s.instructions = instructions_;
    for (unsigned bit = 0; bit < Pi::kCauseCount; ++bit) s.interrupts[bit] = pi_.interrupts(bit);
    s.di_reads = ios_ ? ios_->reads() : di_.reads();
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
