#pragma once

#include "gc/mem1_writes.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "gc/gx/backend.hpp"
#include "gc/gx/gx_state.hpp"
#include "gc/gx/primitives.hpp"
#include "gc/gx/vertex_loader.hpp"
#include "gc/gx_vertex.hpp"
#include "gc/mmio.hpp"
#include "gc/omissions.hpp"

namespace ezy::gc {

namespace gx { class DeferredCopies; }

class Pi;

// The kinds of graphics command the counters tell apart.
enum class GxCommand : std::uint8_t {
    Nop,                    // 0x00
    LoadCpReg,              // 0x08
    LoadXfReg,              // 0x10
    LoadIndexed,            // 0x20/0x28/0x30/0x38 (LOAD_INDX_A..D)
    CallDisplayList,        // 0x40
    InvalidateVertexCache,  // 0x48
    LoadBpReg,              // 0x61
    Primitive,              // 0x80-0xBF
    Count,
};
inline constexpr std::size_t kGxCommandCount = static_cast<std::size_t>(GxCommand::Count);

// What the graphics FIFO saw in one field (design: "Contadores por campo"; see
// GxFifo::end_field).
struct GxCounters {
    std::uint64_t fifo_bytes = 0;                           // written to the FIFO by the pipe
    std::array<std::uint64_t, kGxCommandCount> commands{};  // run, FIFO and display lists
    std::uint64_t primitives = 0;
    std::uint64_t vertices = 0;
};

// The graphics FIFO without drawing (design, "FIFO gráfico (sin dibujar)"): the write-gather
// pipe, the command processor (CP, 0x0C000000) reading the FIFO and display lists, the command
// parser, and the pixel engine (PE, 0x0C001000) events the game waits for. Commands are parsed
// to know their size, answer what the game waits for and be counted; register loads go to the
// GX state and, when sinks are set, primitives and BP side effects to them (see below; sub-project
// 2, Task 1). Sources: Dolphin's
// VideoCommon CommandProcessor.cpp/.h, Fifo.cpp, OpcodeDecoding.h, BPStructs.cpp, BPMemory.h,
// PixelEngine.cpp/.h, CPMemory.cpp/.h and HW/GPFifo.cpp (master, read on 2026-11-23).
//
// Pipe (WriteGatherPipe::write, the brief's write_pipe): the bytes gather in a 32-byte buffer;
// each full buffer is copied to MEM1 at the PI's FIFO write pointer, which then moves 32 bytes
// on, or back to the PI's base when it was at the PI's end (the end register is the address of
// the FIFO's last block: GPFifo::UpdateGatherPipe). A burst outside MEM1 throws BusError with
// its address; its 32 bytes are dropped and the pointers stay, so a later store starts a new
// burst. When the CP is linked (CTRL.GPLinkEnable) the CP's write pointer moves the same
// way within the CP's base/end and the read-write distance grows by 32 (GatherPipeBursted).
// Deviation: Dolphin also copies the CP's base/end/write pointer back to the PI when linked
// with reading on; here the PI keeps its own (games point both at the same FIFO).
//
// CP timing: there is no GPU timing model in this sub-project. The CP runs synchronously: after
// every burst and after writes to CTRL or FIFO_RW_DISTANCE_HI (where Dolphin runs the GPU), it
// reads 32-byte blocks while CTRL.GPReadEnable is set, the distance is not 0 and the read
// pointer is not at an enabled breakpoint (Fifo.cpp's loop); the read pointer wraps from end
// to base like the pipe, the distance drops by 32. Blocks queue as bytes, so a command split
// by a block or by the FIFO's wrap waits for the rest and runs once, whole. A command that throws
// stays queued (the ones before it are done): more data runs into the same error.
//
// CP registers, 16 bits each (a 32-bit access throws: Dolphin registers none), offsets from
// 0x0C000000:
//   00 STATUS   read-only: OverflowHiWatermark 0 (distance > high mark), UnderflowLoWatermark
//               1 (distance < low mark), ReadIdle 2 (distance 0 or read == write pointer),
//               CommandIdle 3 (distance 0, at the breakpoint or reading off), Breakpoint 4
//               (BPEnable and read pointer == breakpoint)
//   02 CTRL     GPReadEnable 0, BPEnable 1, FifoOverflowIntEnable 2, FifoUnderflowIntEnable 3,
//               GPLinkEnable 4, BPInt 5. The CP cause (PI bit 11) is
//               ((Breakpoint && BPInt) || (Overflow && its enable) || (Underflow && its
//               enable)) && GPReadEnable.
//   04 CLEAR    accepted, no effect (Dolphin: "intentionally don't emulate"; the watermark
//               bits are recomputed from the distance anyway); reads 0 (Dolphin's Constant)
//   06 PERF_SELECT  stored, bits 0-2 (Dolphin's DirectWrite mask 0x0007), no effect
//   20/22 FIFO base   24/26 end   28/2A high watermark   2C/2E low watermark
//   30/32 read-write distance   34/36 write pointer   38/3A read pointer   3C/3E breakpoint
//               each a LO (bits 0-15, masked 0xFFE0) / HI (bits 16-31, masked 0x03FF: the
//               GameCube's 26-bit physical mask) pair, physical.
// Any other offset (the metrics registers 0x40-0x64 included) throws BusError.
//
// Commands (OpcodeDecoding.h), in the FIFO and in display lists:
//   00 NOP (1 byte)   08 LOAD_CP_REG (1 + register + 32-bit value)
//   10 LOAD_XF_REG (1 + 32-bit word: count - 1 in bits 16-19, address in 0-15, + 4 * count;
//      bits 20-31 set throw: stricter than Dolphin, which asserts and then uses bits 16-19)   20/28/30/38 LOAD_INDX_A..D (1 + 4)
//   40 CALL_DL (1 + address + size, both & ~31): runs the list from MEM1 at once, then the
//      FIFO goes on. The address is masked & 0x3FFFFFFF first, as Dolphin's
//      Memmap::GetSpanForAddress does, so the SDK's cached (0x8...) and uncached (0xC...)
//      pointers reach their physical address. A list outside MEM1, a list inside a list (the hardware has no nesting;
//      Dolphin ignores it) or a list that ends inside a command throws BusError.
//   48 INVALIDATE_VTX_CACHE (1)   61 LOAD_BP_REG (1 + register 8 bits + value 24 bits)
//   80-BF primitives: opcode bits 3-6 the type, bits 0-2 the VAT group; 1 + 16-bit vertex
//      count + count * the vertex size of that group (VertexFormat).
// Anything else throws BusError naming the opcode and its address (FIFO or list), as does a
// vertex of a format the hardware does not define.
//
// LOAD_CP_REG, LOAD_XF_REG, LOAD_INDX_A..D and LOAD_BP_REG go to the GX register state
// (gx::State, gc/gx/gx_state.hpp, which documents every register): VCD/VAT give the vertex
// size, the rest is drawing state. A register the state does not model throws gx::GxError
// (a BusError) naming it, with the command's address added to the message.
//
// Sinks (a later task wires the drawing to them). With no sink set nothing is decoded and the FIFO
// behaves as without them.
//   draw sink: every primitive, after it is sized, with its type (opcode bits 3-6,
//     gx::Primitive), its VAT group and its vertices decoded by gx::load_vertices (indexed
//     data from MEM1). A loader error stops at the primitive like any command error.
//   BP sink: every LOAD_BP_REG of a register with a side effect (gx::State::bp_has_side_effect:
//     draw done, tokens, EFB copy, bounding box and perf clears, TLUT loads, texture
//     invalidate, preload), as register << 24 | the stored value, after the FIFO's own effects
//     below.
//
// BP side effects the FIFO itself runs (BPStructs.cpp):
//   45 draw done: low byte 0x02 raises the PE finish signal; any other value throws.
//   47 token: the PE token = value bits 0-15.   48 token with interrupt: also raises the PE
//      token signal.
//   52 EFB copy (UPE_Copy): gx::efb_copy (gc/gx/efb_copy.hpp documents it) on the backend: a
//      copy to the XFB reads the EFB rectangle through the backend and writes it to MEM1 as
//      YUV 4:2:2, with or without clear; with clear, the rectangle is then cleared through the
//      backend (also for a copy to a texture, which itself is accepted with no effect until
//      Task 6). An XFB area outside MEM1 throws BusError (gx::GxError) with its address.
//   Every other BP register is store-only here (drawing state, in gx::State).
//
// PE registers, 16 bits (a 32-bit access throws), offsets from 0x0C001000:
//   00 ZCONF  02 ALPHACONF  04 DSTALPHACONF  06 ALPHAMODE  08 ALPHAREAD: stored, no effect
//   0A CTRL   PETokenEnable 0, PEFinishEnable 1; writing 1 to bit 2 clears the token signal,
//             to bit 3 the finish signal; those two are write-only and read 0 (Dolphin).
//             PI cause 9 = token signal && PETokenEnable; cause 10 = finish signal &&
//             PEFinishEnable.
//   0E TOKEN  read-only, the last BP token.
// Any other offset (the bounding box and the performance counters) throws BusError.
class GxFifo final : public WriteGatherPipe {
public:
    void set_mem1_writes(Mem1Writes writes) { writes_ = writes; }
    static constexpr std::uint32_t kBurst = 32;

    // `mem1` is MEM1 in guest order (Memory::mem1()); the PE and CP causes go to `pi`, the
    // pipe writes at its FIFO registers.
    GxFifo(Pi& pi, std::span<std::uint8_t> mem1);
    GxFifo(const GxFifo&) = delete;
    GxFifo& operator=(const GxFifo&) = delete;

    ~GxFifo() override;

    // Has a thread of its own run the commands, reading `mem1`, a view of MEM1 it can use while
    // the Gekko runs. The Gekko waits for it at an EFB copy in the FIFO, any access to the CP's or
    // PE's registers, and sync(). Sinks and the backend are then called on that thread. (What the
    // guest changes in MEM1 before one of those points can reach earlier commands, as on the
    // console.) The interrupt of a token or a draw done comes when the thread gets there, as on
    // the console too: poll() lets it stop the Gekko for that moment. A game that sends a whole
    // frame at once computes the next one meanwhile. Reading the CP's pointers does not wait for
    // the vertices to be loaded, only for the commands, unless the guest asks again with
    // nothing written since.
    // A game can also let a whole frame pile up behind a breakpoint and then set the CP reading.
    // The Gekko goes on meanwhile: poll() lets the thread have it still for a copy or a token, and
    // brings the interrupt at the end. The CP's read pointer and distance then tell how far the
    // thread is, without waiting for it: a game looks at them for room before each batch. They
    // do wait when little room is left, or when it asks over and over and writes nothing in between.
    // Nor does it wait to answer the interrupt of a token or a draw done in that frame.
    void start_thread(std::span<const std::uint8_t> mem1);
    void stop_thread();
    // Until every command written so far is done. Throws what one threw.
    void sync();
    // The interrupt of a token or a draw done may come late, when the thread gets there, but not
    // later than the console's GX could take: the game may count on it, and write its next commands
    // half way through when it comes. `clock` gives the Gekko's cycles.
    void set_clock(std::function<std::uint64_t()> clock) { clock_ = std::move(clock); }
    // Cycles until the Gekko has to wait for one.
    [[nodiscard]] std::uint64_t cycles_until_owed(std::uint64_t now) const {
        return owed_.empty() ? ~std::uint64_t{0} : owed_.front().when > now ? owed_.front().when - now : 0;
    }
    // Between instructions, often.
    void poll(std::uint64_t now) {
        if (!owed_.empty() && owed_.front().when <= now) collect_owed(now);
        poll();
    }
    void poll() {
        if (worker_ && (worker_->reading || worker_->gate.load(std::memory_order_relaxed) == Worker::kWanted)) attend();
    }
    // The thread has nothing to do, or there is none.
    [[nodiscard]] bool idle() const {
        return !worker_ || (!worker_->reading && worker_->written == worker_->done.load(std::memory_order_acquire));
    }
    // The Gekko only waits for an interrupt: until the CP has read all it can.
    void finish_reading() {
        if (worker_ && (worker_->reading || worker_->written != worker_->done.load(std::memory_order_acquire))) sync();
    }

    jit::GatherBuffer* buffer() noexcept override { return &gather_; }
    void write(std::span<const std::uint8_t> bytes) override;
    void store(std::uint64_t value, unsigned bytes) override;
    // The PI's FIFO reset (PI 0x18 bit 0, GXAbortFrame): the gathered bytes and the CP's
    // partial command are dropped (Dolphin's ResetGatherPipe and ResetVideoBuffer).
    void reset_pipe();

    // The register blocks, for Memory::map_mmio.
    MmioHandler& cp() { return cp_regs_; }
    MmioHandler& pe() { return pe_regs_; }
    // The EFB as the Gekko sees it (GXPeekZ, GXPeekARGB, GXPokeZ...), for Memory::set_efb: a word
    // per pixel, x in bits 2-11 of the offset and y in 12-21, its depth with bit 22 and its color
    // (ARGB) without. Reads come after every command written so far. The formats with less than
    // eight bits a channel or 24 of depth read back with theirs, and PE 08 says what an alpha
    // reads as. A write goes straight to the pixel: the PE's blending and tests for these (PE 00
    // to 06) are not modeled.
    // With deferred copies, a read near one of the last few fields gives what was there then, and
    // asks for the present value without waiting: a game that looks at the same places every
    // frame (is the sun hidden?) would otherwise stop for the GPU each time.
    MmioHandler& efb() { return efb_window_; }

    // The field in progress, and the last finished one. end_field() (the machine calls it at
    // each field start) moves the first into the second and starts again from zero.
    [[nodiscard]] const GxCounters& counters() const { return counters_; }
    [[nodiscard]] const GxCounters& last_field() const { return last_field_; }
    void end_field() {
        ++fields_;
        last_field_ = counters_;
        counters_ = {};
    }
    [[nodiscard]] const VertexFormat& vertex_format() const { return state_.vertex_format(); }
    [[nodiscard]] std::uint32_t bp(std::uint8_t reg) const { return state_.bp(reg); }
    [[nodiscard]] const gx::State& state() const { return state_; }
    // For the HLE boot, which sets the XF state the IPL leaves (hle_boot_gx).
    [[nodiscard]] gx::State& state() { return state_; }

    // The graphics device the EFB copies read and clear (not owned; it must outlive the FIFO or
    // be replaced first). nullptr, and the default, is a gx::NullBackend of the FIFO's own,
    // which reads back black.
    void set_backend(gx::Backend* backend) { backend_ = backend ? backend : own_backend_.get(); }
    [[nodiscard]] gx::Backend& backend() { return *backend_; }
    // Not owned; nullptr (the default) copies synchronously.
    void set_deferred_copies(gx::DeferredCopies* deferred) { deferred_ = deferred; }
    // MEM1 is stable within synchronous CP execution until the next EFB copy.
    [[nodiscard]] std::uint64_t mem1_epoch() const { return mem1_epoch_; }

    using DrawSink = std::function<void(std::uint8_t primitive, std::uint8_t vat, std::vector<gx::LoadedVertex>&&)>;
    using BpSink = std::function<void(std::uint32_t)>;
    // See the class comment; an empty function removes the sink.
    void set_draw_fence(std::function<void()> fence) { fence_ = std::move(fence); }
    // A consumer may exchange the vertex buffer for reusable storage.
    using BatchSink = std::function<void(std::span<const gx::PrimitiveRange>, std::vector<gx::LoadedVertex>&)>;
    void set_draw_sink(DrawSink sink) { draw_sink_ = std::move(sink); batch_sink_ = {}; }
    void set_batch_sink(BatchSink sink) { batch_sink_ = std::move(sink); draw_sink_ = {}; }
    // Instead of the batch sink: the commands as they are, for a sink that decodes them
    // (gx::load_batch), possibly later and on another thread. A batch from a display list
    // points into MEM1, another is only valid during the call. `loaded` has to wait until no
    // earlier batch will be read from MEM1: the guest is about to learn that the GX is done
    // with what it sent. The state's last normal is the sink's business (gx::take_last_normal).
    struct RawSink {
        std::function<void(const gx::RawBatch&, bool in_mem1)> batch;
        std::function<void()> loaded;
    };
    void set_raw_sink(RawSink sink) { raw_sink_ = std::move(sink); }
    void set_bp_sink(BpSink sink) { bp_sink_ = std::move(sink); }
    // Not owned; nullptr (the default): what is not modeled throws.
    void set_omissions(Omissions* omissions) { omissions_ = omissions; }

private:
    struct CpRegs final : MmioHandler {
        explicit CpRegs(GxFifo& f) : fifo(f) {}
        std::uint16_t read16(std::uint32_t offset) override { return fifo.cp_read16(offset); }
        std::uint32_t read32(std::uint32_t offset) override;
        void write16(std::uint32_t offset, std::uint16_t value) override { fifo.cp_write16(offset, value); }
        void write32(std::uint32_t offset, std::uint32_t value) override;
        GxFifo& fifo;
    };
    struct PeRegs final : MmioHandler {
        explicit PeRegs(GxFifo& f) : fifo(f) {}
        std::uint16_t read16(std::uint32_t offset) override { return fifo.pe_read16(offset); }
        std::uint32_t read32(std::uint32_t offset) override;
        void write16(std::uint32_t offset, std::uint16_t value) override { fifo.pe_write16(offset, value); }
        void write32(std::uint32_t offset, std::uint32_t value) override;
        GxFifo& fifo;
    };
    struct EfbWindow final : MmioHandler {
        explicit EfbWindow(GxFifo& f) : fifo(f) {}
        std::uint16_t read16(std::uint32_t offset) override;
        std::uint32_t read32(std::uint32_t offset) override { return fifo.efb_read(offset); }
        void write16(std::uint32_t offset, std::uint16_t value) override;
        void write32(std::uint32_t offset, std::uint32_t value) override { fifo.efb_write(offset, value); }
        GxFifo& fifo;
    };
    // Where a run of commands comes from, for the addresses in errors.
    struct Source {
        bool list;            // a display list (else the FIFO)
        bool linear;          // `base` is where the run is in MEM1: a list, or FIFO blocks in place
        std::uint32_t base;
        std::size_t origin;   // else: the run's first byte's index in pending_
    };

    std::uint16_t cp_read16(std::uint32_t offset);
    // Half of the read pointer or the distance as the thread reads, if that is a good answer.
    std::optional<std::uint16_t> read_meanwhile(std::uint32_t offset);
    void cp_write16(std::uint32_t offset, std::uint16_t value);
    std::uint16_t pe_read16(std::uint32_t offset);
    void pe_write16(std::uint32_t offset, std::uint16_t value);
    std::uint32_t efb_read(std::uint32_t offset);
    std::uint32_t efb_pixel_value(gx::Rect at, bool depth);
    void efb_write(std::uint32_t offset, std::uint32_t value);

    void burst();
    // Reads and runs the FIFO while the CP may (see the class comment), then updates the CP
    // cause.
    void run_cp();
    void consume();
    // The thread.
    void notice_burst();  // the Gekko has completed one that the thread will read
    void submit();
    void work();
    void await_gekko();   // on it, before what the Gekko can see at once
    void release_gekko();  // and after
    void start_reading();  // the thread reads the FIFO up to the breakpoint while the Gekko goes on
    void attend();
    void grant();
    void catch_up(std::uint64_t most);
    void owe();  // the burst just written has a token or a draw done
    void collect_owed(std::uint64_t now);
    [[nodiscard]] bool asks_for_idle(std::uint32_t offset);
    // Runs the complete commands at the start of `data`. `pos` ends as the bytes they took (a
    // command cut short by the end of `data` is left); it moves past each command as it
    // completes, so after a throw it is the offending command's offset.
    void run_commands(std::span<const std::uint8_t> data, const Source& source, std::size_t& pos);
    // CALL_DL's two words, as written.
    void call_display_list(std::uint32_t pointer, std::uint32_t raw_size);
    void load_bp_reg(std::uint8_t reg, std::uint32_t value, std::uint32_t at);
    // The BP side effects the FIFO runs itself (the class comment), on the stored value.
    void run_bp_effect(std::uint8_t reg, std::uint32_t stored, std::uint32_t at);
    void efb_copy(std::uint32_t copy, std::uint32_t at);
    [[nodiscard]] std::uint32_t address_of(const Source& source, std::size_t offset) const;

    void wait_loaded() const { if (raw_sink_.loaded) raw_sink_.loaded(); }

    // The CP register a FIFO offset (0x20-0x3E) is a half of.
    std::uint32_t& fifo_register(std::uint32_t offset);
    [[nodiscard]] bool at_breakpoint() const;
    [[nodiscard]] std::uint16_t cp_status() const;
    void update_cp_irq();
    void update_pe_irq();
    // The guest is answering an interrupt of the PE while the thread reads on. The thread only
    // changes them with the Gekko still, and the answer does not depend on what comes later.
    [[nodiscard]] bool answering_pe() const;

    Pi& pi_;
    std::span<std::uint8_t> mem1_;
    Mem1Writes writes_;
    gx::DeferredCopies* deferred_ = nullptr;
    Omissions* omissions_ = nullptr;
    CpRegs cp_regs_{*this};
    PeRegs pe_regs_{*this};
    EfbWindow efb_window_{*this};

    jit::GatherBuffer gather_;
    static_assert(jit::GatherBuffer::kSize == kBurst);

    // CP
    std::uint16_t cp_ctrl_ = 0, perf_select_ = 0;
    std::uint32_t base_ = 0, end_ = 0, hi_mark_ = 0, lo_mark_ = 0, distance_ = 0, wptr_ = 0, rptr_ = 0,
                  breakpoint_ = 0;
    std::vector<std::uint8_t> pending_;          // FIFO blocks read, whole, oldest first
    std::vector<std::uint32_t> pending_blocks_;  // each block's address
    std::size_t pending_pos_ = 0;                // first byte of pending_ not yet run

    // The CP/XF/BP register state and the sinks.
    gx::State state_;
    std::unique_ptr<gx::Backend> own_backend_ = gx::make_null_backend();
    gx::Backend* backend_ = own_backend_.get();
    std::uint64_t mem1_epoch_ = 0;
    DrawSink draw_sink_;
    BatchSink batch_sink_;
    RawSink raw_sink_;
    std::function<void()> fence_;
    std::vector<gx::PrimitiveRange> ranges_;
    std::vector<gx::LoadedVertex> batch_;
    BpSink bp_sink_;

    // The thread, if it runs. `written`, `given`, `submitted` and `done` count the bursts since it
    // started, and the times the CP was set reading.
    struct Worker {
        static constexpr int kOpen = 0, kWanted = 1, kGranted = 2;
        std::thread thread;
        std::uint64_t written = 0;                 // the Gekko's: completed, submitted or not
        std::uint64_t bursts = 0;                  // of those, the bursts
        std::uint32_t unread = 0;                  // while `reading`: the most the FIFO can hold
        std::uint32_t wptr = 0;                    // and where the pipe writes
        // The distance and the read pointer the guest last saw meanwhile, and in which burst.
        // Whoever has read half of one gets the other half of the same.
        struct Seen {
            std::uint32_t value = 0;
            std::uint64_t written = 0;
            int half_left = -1;
            unsigned times = 0;  // it has asked in that burst
        };
        std::array<Seen, 2> seen;
        // By FIFO register half: `written` + 1 when the guest last read it.
        std::array<std::uint64_t, 16> asked{};
        bool reading = false;                      // set going by start_reading(); its end is still to be seen
        bool holding = false;                      // the thread's: it has the gate
        std::uint64_t given = 0;                   // the Gekko's copy of `submitted`
        std::uint8_t last = 0;                     // the last byte written
        bool sync_next = false;                    // a command to wait for may end in the next burst
        alignas(64) std::atomic<std::uint64_t> submitted{0};
        std::atomic<std::uint64_t> bursts_given{0};
        alignas(64) std::atomic<std::uint64_t> done{0};
        std::atomic<std::uint32_t> read_to{0};     // the block of the FIFO with the command it runs
        std::atomic<bool> waiting{false};          // the Gekko is in sync()
        std::atomic<int> gate{kOpen};              // the thread wants the Gekko to stop, and it has
        std::exception_ptr failure;                // with it nothing more runs
    };
    std::unique_ptr<Worker> worker_;
    struct Owed {
        std::uint64_t when = 0, written = 0;  // Worker::written with the command
    };
    std::deque<Owed> owed_;
    std::uint64_t gx_free_ = 0;       // when the console's GX would be done with what it has
    std::uint64_t owed_bursts_ = 0;   // Worker::bursts at the last of them
    std::function<std::uint64_t()> clock_;
    std::span<const std::uint8_t> read_;  // MEM1 for whoever runs the commands

    // The EFB pixels the Gekko has read lately.
    struct Peek {
        int x = 0, y = 0;
        bool depth = false;
        std::uint32_t value = 0;
        std::uint64_t field = 0;  // when it was last asked for
        std::shared_ptr<std::atomic<std::uint64_t>> next;  // the value on its way
    };
    std::vector<Peek> peeks_;
    std::uint64_t fields_ = 0;

    // PE
    std::uint16_t pe_ctrl_ = 0;  // the two enables
    std::array<std::uint16_t, 5> pe_config_{};
    std::atomic<std::uint16_t> pe_token_{0};  // one without an interrupt changes it at any time
    bool token_signal_ = false, finish_signal_ = false;
    // The thread can get to the next one before the guest has answered the interrupt of the one
    // before. On the console there is drawing in between, and games count on one for each: these
    // come after the answer. Changed with the Gekko still.
    unsigned later_finishes_ = 0;
    std::deque<std::uint16_t> later_tokens_;
    std::atomic<bool> tokens_wait_{false};  // later_tokens_ is not empty

    GxCounters counters_, last_field_;
};

}  // namespace ezy::gc
