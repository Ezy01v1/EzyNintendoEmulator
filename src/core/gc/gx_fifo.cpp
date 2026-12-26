#include "gc/gx_fifo.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#include "gc/gekko/gekko.hpp"
#include "gc/gx/deferred_copies.hpp"
#include "gc/gx/efb_copy.hpp"
#include "gc/memory.hpp"
#include "gc/pi.hpp"

#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace ezy::gc {

namespace {
constexpr std::uint32_t kCpBlock = Memory::mmio_block_base(MmioBlock::Cp);
constexpr std::uint32_t kPeBlock = Memory::mmio_block_base(MmioBlock::Pe);

// CP CTRL (Dolphin's UCPCtrlReg) and STATUS (UCPStatusReg) bits.
constexpr std::uint16_t kGpReadEnable = 1u << 0, kBpEnable = 1u << 1, kOverflowIntEnable = 1u << 2,
                        kUnderflowIntEnable = 1u << 3, kGpLinkEnable = 1u << 4, kBpInt = 1u << 5;
constexpr std::uint16_t kCtrlBits = 0x3F;
constexpr std::uint16_t kStOverflow = 1u << 0, kStUnderflow = 1u << 1, kStReadIdle = 1u << 2,
                        kStCommandIdle = 1u << 3, kStBreakpoint = 1u << 4;
// The FIFO registers' halves: LO 32-byte aligned, HI the GameCube's 26-bit physical range
// (Dolphin's WMASK_LO_ALIGN_32BIT and WMASK_HI_RESTRICT).
constexpr std::uint16_t kLoMask = 0xFFE0, kHiMask = 0x03FF;
constexpr std::uint32_t kAddressMask = 0x03FFFFE0;
constexpr std::uint32_t kCpStatus = 0x00, kCpCtrl = 0x02, kCpClear = 0x04, kCpPerfSelect = 0x06,
                        kCpFifoFirst = 0x20, kCpFifoLast = 0x3E, kCpDistance = 0x30, kCpDistanceHi = 0x32,
                        kCpRptr = 0x38;

// PE (Dolphin's PixelEngine.h): CTRL bits and registers.
constexpr std::uint16_t kPeTokenEnable = 1u << 0, kPeFinishEnable = 1u << 1, kPeTokenAck = 1u << 2,
                        kPeFinishAck = 1u << 3;
constexpr std::uint32_t kPeConfigLast = 0x08, kPeCtrl = 0x0A, kPeToken = 0x0E;

// BP registers with side effects (BPMemory.h).
constexpr std::uint8_t kBpDrawDone = 0x45, kBpToken = 0x47, kBpTokenInt = 0x48, kBpCopy = 0x52;

std::string hex32(std::uint32_t value) {
    char b[11];
    std::snprintf(b, sizeof b, "0x%08X", value);
    return b;
}
std::string hex8(unsigned value) {
    char b[5];
    std::snprintf(b, sizeof b, "0x%02X", value & 0xFFu);
    return b;
}

[[noreturn]] void unmodeled(const char* block, std::uint32_t base, const char* what, std::uint32_t offset) {
    char b[16];
    std::snprintf(b, sizeof b, "%X", offset);
    throw UnmodeledRegister(std::string(what) + " of the unmodeled " + block + " register at offset 0x" + b, base + offset);
}

// Runs a state or loader call; a GxError gets the command's address in its message, or goes to
// the omissions (then this is false).
template <typename Fn>
bool with_address(Omissions* omissions, std::uint32_t at, Fn&& fn) {
    try {
        fn();
        return true;
    } catch (const gx::GxError& e) {
        if (omissions && omissions->add(e.detail)) return false;
        throw gx::GxError(e.detail + " (the command at " + hex32(at) + ")", e.word_or_address);
    }
}

std::uint32_t be16(const std::uint8_t* p) { return std::uint32_t{p[0]} << 8 | p[1]; }
std::uint32_t be24(const std::uint8_t* p) { return std::uint32_t{p[0]} << 16 | std::uint32_t{p[1]} << 8 | p[2]; }
std::uint32_t be32(const std::uint8_t* p) { return be16(p) << 16 | be16(p + 2); }

// The next 32-byte block of a FIFO whose `end` is the address of its last block.
std::uint32_t next_block(std::uint32_t at, std::uint32_t base, std::uint32_t end) {
    return at == end ? base : (at + GxFifo::kBurst) & kAddressMask;
}
}  // namespace

GxFifo::GxFifo(Pi& pi, std::span<std::uint8_t> mem1) : pi_(pi), mem1_(mem1), state_(mem1), read_(mem1) {}

GxFifo::~GxFifo() { stop_thread(); }

// --- The write-gather pipe ---

void GxFifo::write(std::span<const std::uint8_t> bytes) {
    while (!bytes.empty()) {
        const auto n = std::min<std::size_t>(bytes.size(), kBurst - gather_.count);
        std::memcpy(gather_.data + gather_.count, bytes.data(), n);
        gather_.count += static_cast<std::uint32_t>(n);
        if (gather_.count == kBurst) burst();
        bytes = bytes.subspan(n);
    }
}

void GxFifo::store(std::uint64_t value, unsigned bytes) {
    // Nearly always the last bytes of a burst.
    if constexpr (std::endian::native == std::endian::little) {
        if (gather_.count + bytes == kBurst) {
            auto* to = gather_.data + gather_.count;
            switch (bytes) {
                case 8:
                    for (int i = 0; i < 8; ++i) to[i] = static_cast<std::uint8_t>(value >> (56 - 8 * i));
                    break;
                case 4: to[0] = static_cast<std::uint8_t>(value >> 24), to[1] = static_cast<std::uint8_t>(value >> 16); [[fallthrough]];
                case 2: to[bytes - 2] = static_cast<std::uint8_t>(value >> 8); [[fallthrough]];
                default: to[bytes - 1] = static_cast<std::uint8_t>(value); break;
            }
            burst();
            return;
        }
    }
    WriteGatherPipe::store(value, bytes);
}

void GxFifo::burst() {
    gather_.count = 0;  // first: a burst that throws is dropped, the next store starts a new one
    const std::uint32_t at = pi_.fifo_write_pointer();
    if (std::uint64_t{at} + kBurst > mem1_.size()) {
        throw BusError("the write-gather pipe's burst to " + hex32(at) + " is outside MEM1", at);
    }
    writes_.note(at, kBurst);
    std::memcpy(mem1_.data() + at, gather_.data, kBurst);
    counters_.fifo_bytes += kBurst;
    if (at == pi_.fifo_end()) pi_.wrap_fifo();
    else pi_.set_fifo_write_pointer(at + kBurst);
    const bool linked = (cp_ctrl_ & kGpLinkEnable) != 0;  // Dolphin's GatherPipeBursted
    if (worker_ && worker_->reading && !linked) return poll();
    if (worker_ && linked && (cp_ctrl_ & kGpReadEnable) && (worker_->reading || !(cp_ctrl_ & kBpEnable))) return notice_burst();
    sync();
    if (linked) {
        wptr_ = next_block(wptr_, base_, end_);
        distance_ += kBurst;
    }
    run_cp();
}

void GxFifo::reset_pipe() {
    sync();
    gather_.count = 0;
    pending_.clear();
    pending_blocks_.clear();
    pending_pos_ = 0;
}

// --- The command processor ---

bool GxFifo::at_breakpoint() const { return (cp_ctrl_ & kBpEnable) && rptr_ == breakpoint_; }

std::uint16_t GxFifo::cp_status() const {
    std::uint16_t status = 0;
    if (distance_ > hi_mark_) status |= kStOverflow;
    if (distance_ < lo_mark_) status |= kStUnderflow;
    if (distance_ == 0 || rptr_ == wptr_) status |= kStReadIdle;
    if (distance_ == 0 || at_breakpoint() || !(cp_ctrl_ & kGpReadEnable)) status |= kStCommandIdle;
    if (at_breakpoint()) status |= kStBreakpoint;
    return status;
}

void GxFifo::update_cp_irq() {
    const std::uint16_t status = cp_status();
    const bool cause = ((status & kStBreakpoint) && (cp_ctrl_ & kBpInt)) ||
                       ((status & kStOverflow) && (cp_ctrl_ & kOverflowIntEnable)) ||
                       ((status & kStUnderflow) && (cp_ctrl_ & kUnderflowIntEnable));
    pi_.set_cause(Pi::kCp, cause && (cp_ctrl_ & kGpReadEnable));
}

void GxFifo::run_cp() {
    consume();
    update_cp_irq();
}

void GxFifo::consume() {
    ++mem1_epoch_;  // CPU, FIFO writes and DMA may have changed any texture since our last call.
    gx::ScopedTimer timer(backend_->profile, &gx::Profile::run_cp);
    while ((cp_ctrl_ & kGpReadEnable) && distance_ != 0 && !at_breakpoint()) {
        const std::uint32_t at = rptr_;
        if (std::uint64_t{at} + kBurst > read_.size()) {
            throw BusError("the CP's FIFO read at " + hex32(at) + " is outside MEM1", at);
        }
        // The blocks up to the breakpoint or the wrap.
        std::uint32_t length = kBurst;
        if (at <= end_) {
            length = std::min({distance_, end_ - at + kBurst, static_cast<std::uint32_t>(read_.size() - at) & ~(kBurst - 1)});
            if ((cp_ctrl_ & kBpEnable) && breakpoint_ > at) length = std::min(length, breakpoint_ - at);
        }
        rptr_ = next_block(at + length - kBurst, base_, end_);
        distance_ -= length;  // a multiple of 32: its LO half is 32-byte aligned
        const auto queue = [&](std::uint32_t from) {
            pending_.insert(pending_.end(), read_.begin() + from, read_.begin() + at + length);
            for (; from < at + length; from += kBurst) pending_blocks_.push_back(from);
        };
        if (pending_.empty()) {
            // In place. What is left of the last command waits for the next blocks.
            std::size_t ran = 0;
            const auto keep = [&] {
                if (ran == length) return;
                queue(at + static_cast<std::uint32_t>(ran / kBurst * kBurst));
                pending_pos_ = ran % kBurst;
            };
            try {
                run_commands(read_.subspan(at, length), {false, true, at, 0}, ran);
            } catch (...) {
                keep();
                throw;
            }
            keep();
            continue;
        }
        queue(at);

        const Source source{false, false, 0, pending_pos_};
        std::size_t ran = 0;
        try {
            run_commands(std::span<const std::uint8_t>(pending_).subspan(pending_pos_), source, ran);
        } catch (...) {
            pending_pos_ += ran;  // the commands before the offending one are done
            throw;
        }
        pending_pos_ += ran;
        // Drop the blocks that are run to their end.
        const std::size_t done = pending_pos_ / kBurst;
        pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(done * kBurst));
        pending_blocks_.erase(pending_blocks_.begin(), pending_blocks_.begin() + static_cast<std::ptrdiff_t>(done));
        pending_pos_ -= done * kBurst;
    }
}

// --- The thread ---

namespace {
thread_local bool on_worker = false;
// The Gekko and the thread mostly wait for each other for less than a wake-up takes.
constexpr int kSpins = 4000;
template <typename Ready>
bool spin(Ready ready) {
    for (int i = 0; i < kSpins; ++i) {
        if (ready()) return true;
#if defined(_M_X64) || defined(__SSE2__)
        _mm_pause();
#endif
    }
    return false;
}
constexpr std::uint64_t kStop = ~std::uint64_t{0};
// Asking this often where the CP is, with nothing written in between, is waiting for it.
constexpr unsigned kPolls = 64;
constexpr std::uint64_t kSubmitBursts = 16, kMaxBehind = 1024;

// What the Gekko can notice without asking the PE: the thread has it still meanwhile. A token
// without an interrupt only shows in the token register, and pe_read16() waits for the thread.
bool stops_gekko(std::uint8_t reg) { return reg == kBpDrawDone || reg == kBpTokenInt || reg == kBpCopy; }

// Whether LOAD_BP_REG of one of these registers can start in these bytes, the first being the
// one before `block`. (Any two such bytes count, also inside other data.)
template <std::uint8_t... Regs>
bool may_load(std::uint8_t before, const std::uint8_t* block) {
#if defined(_M_X64) || defined(__SSE2__)
    auto found = _mm_setzero_si128();
    auto carry = _mm_cvtsi32_si128(before);
    for (int i = 0; i < 32; i += 16) {
        const auto reg = _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + i));
        const auto op = _mm_or_si128(_mm_slli_si128(reg, 1), carry);  // the byte before each
        carry = _mm_srli_si128(reg, 15);
        const auto is_load = _mm_cmpeq_epi8(op, _mm_set1_epi8(0x61));
        ((found = _mm_or_si128(found, _mm_and_si128(_mm_cmpeq_epi8(reg, _mm_set1_epi8(static_cast<char>(Regs))), is_load))), ...);
    }
    return _mm_movemask_epi8(found) != 0;
#else
    for (std::size_t i = 0; i < GxFifo::kBurst; before = block[i++])
        if (before == 0x61 && ((block[i] == Regs) || ...)) return true;
    return false;
#endif
}
// A copy changes MEM1, and the Gekko waits for it at once. An interrupt comes when it comes, as on
// the console: the game computes its next frame while the GX finishes this one.
bool may_need_sync(std::uint8_t before, const std::uint8_t* block) { return may_load<kBpCopy>(before, block); }
bool may_interrupt(std::uint8_t before, const std::uint8_t* block) { return may_load<kBpDrawDone, kBpTokenInt>(before, block); }
}  // namespace

void GxFifo::start_thread(std::span<const std::uint8_t> mem1) {
    if (worker_) return;
    read_ = mem1;
    state_.set_mem1(mem1);
    worker_ = std::make_unique<Worker>();
    worker_->thread = std::thread([this] { work(); });
}

void GxFifo::stop_thread() {
    if (!worker_) return;
    auto& w = *worker_;
    submit();
    w.waiting = true;  // the thread must not wait for us
    grant();
    for (auto done = w.done.load(); done != w.given; done = w.done.load()) w.done.wait(done);
    w.submitted = kStop;
    w.submitted.notify_one();
    w.thread.join();
    worker_.reset();
    owed_.clear();
    owed_bursts_ = 0;
    read_ = mem1_;
    state_.set_mem1(mem1_);
}

void GxFifo::submit() {
    auto& w = *worker_;
    if (w.given == w.written) return;
    w.given = w.written;
    w.bursts_given.store(w.bursts, std::memory_order_release);
    w.submitted.store(w.given);
    w.submitted.notify_one();
}

// The console's GX takes tens of cycles for each byte of a real picture. With less than that, a game
// that sends little is not left without its interrupt while a shader is compiled.
constexpr std::uint64_t kCyclesPerByte = 12;

void GxFifo::owe() {
    const auto& w = *worker_;
    if (!clock_) return;
    while (!owed_.empty() && w.done.load(std::memory_order_acquire) >= owed_.front().written) owed_.pop_front();
    gx_free_ = std::max(gx_free_, clock_()) + (w.bursts - std::exchange(owed_bursts_, w.bursts)) * kBurst * kCyclesPerByte;
    owed_.push_back({gx_free_, w.written + 1});  // its value can be in the next burst
}

void GxFifo::collect_owed(std::uint64_t now) {
    while (!owed_.empty() && owed_.front().when <= now) {
        const auto upto = owed_.front().written;
        owed_.pop_front();
        if (worker_) catch_up(worker_->written - std::min(upto, worker_->written));
    }
}

void GxFifo::notice_burst() {
    auto& w = *worker_;
    const bool now = w.sync_next, interrupts = may_interrupt(w.last, gather_.data);
    w.sync_next = may_need_sync(w.last, gather_.data);  // its value can be in the next burst
    w.last = gather_.data[kBurst - 1];
    ++w.written;
    ++w.bursts;
    if (interrupts) owe();
    if (w.reading) {
        // This burst waits behind the breakpoint. Only a FIFO that fills up concerns the Gekko.
        w.unread += kBurst;
        w.wptr = next_block(w.wptr, base_, end_);
        if (w.written - w.given >= kSubmitBursts) submit();
        if (w.unread <= hi_mark_) return poll();
        sync();
        return update_cp_irq();
    }
    if (now || w.sync_next || w.gate.load(std::memory_order_relaxed) == Worker::kWanted) return sync();
    if (w.written - w.given >= kSubmitBursts) submit();
    // The FIFO is a ring in MEM1: do not let the guest come round over what is not read yet.
    const std::uint64_t most = std::min<std::uint64_t>(kMaxBehind, (end_ - base_) / kBurst / 2);
    if (w.written - w.done.load(std::memory_order_relaxed) > most) catch_up(most);
}

// Lets the thread come within `most` of the Gekko, which stays at its service.
void GxFifo::catch_up(std::uint64_t most) {
    auto& w = *worker_;
    submit();
    const auto caught_up = [&] {
        attend();
        return w.written - w.done.load(std::memory_order_acquire) <= most;
    };
    while (!spin(caught_up)) std::this_thread::yield();
}

void GxFifo::sync() {
    if (!worker_ || on_worker) return;
    auto& w = *worker_;
    submit();
    if (w.done.load() != w.given) {
        w.waiting = true;
        grant();
        const auto finished = [&] { return w.done.load(std::memory_order_acquire) == w.given; };
        if (!spin(finished))
            for (auto done = w.done.load(); done != w.given; done = w.done.load()) w.done.wait(done);
        w.waiting = false;
    }
    if (std::exchange(w.reading, false)) update_cp_irq();
    if (w.failure) std::rethrow_exception(w.failure);
}

void GxFifo::await_gekko() {
    if (!on_worker) return;
    auto& w = *worker_;
    if (w.waiting) return;
    // For a command in a display list, or while the CP reads up to a breakpoint: the Gekko saw
    // the others coming. Of the two flags at least one side sees the other's.
    w.gate = Worker::kWanted;
    if (w.waiting) {
        w.gate = Worker::kOpen;
        return;
    }
    if (!spin([&] { return w.gate.load() != Worker::kWanted; })) w.gate.wait(Worker::kWanted);
    w.holding = true;
}

void GxFifo::release_gekko() {
    if (!on_worker || !std::exchange(worker_->holding, false)) return;
    worker_->gate = Worker::kOpen;
    worker_->gate.notify_one();
}

// Lets the thread go on if it waits for the Gekko, which has stopped.
void GxFifo::grant() {
    auto wanted = Worker::kWanted;
    if (worker_->gate.compare_exchange_strong(wanted, Worker::kGranted)) worker_->gate.notify_one();
}

void GxFifo::attend() {
    auto& w = *worker_;
    if (on_worker) return;
    if (w.gate.load() == Worker::kWanted) {
        grant();
        if (!spin([&] { return w.gate.load() != Worker::kGranted; })) w.gate.wait(Worker::kGranted);
    }
    if (w.reading && w.done.load(std::memory_order_acquire) == w.given) sync();
}

void GxFifo::start_reading() {
    auto& w = *worker_;
    update_cp_irq();  // as it is before anything is read
    w.unread = distance_;
    w.wptr = wptr_;
    w.read_to.store(rptr_, std::memory_order_relaxed);
    w.reading = true;
    ++w.written;
    submit();
}

void GxFifo::work() {
    on_worker = true;
    auto& w = *worker_;
    std::uint64_t at = 0, bursts = 0;
    for (;;) {
        spin([&] { return w.submitted.load(std::memory_order_acquire) != at; });
        w.submitted.wait(at);
        const auto to = w.submitted.load();
        if (to == kStop) return;
        if (!w.failure) {
            try {
                const auto given = w.bursts_given.load(std::memory_order_acquire);
                distance_ += static_cast<std::uint32_t>(given - bursts) * kBurst;
                for (; bursts != given; ++bursts) wptr_ = next_block(wptr_, base_, end_);
                consume();
            } catch (...) {
                w.failure = std::current_exception();
            }
        }
        at = to;
        w.done.store(at);
        if (w.waiting) w.done.notify_one();
    }
}

std::uint32_t GxFifo::address_of(const Source& source, std::size_t offset) const {
    if (source.linear) return source.base + static_cast<std::uint32_t>(offset);
    const std::size_t k = source.origin + offset;
    return pending_blocks_[k / kBurst] + static_cast<std::uint32_t>(k % kBurst);
}

void GxFifo::run_commands(std::span<const std::uint8_t> data, const Source& source, std::size_t& pos) {
    auto counted = [this](GxCommand kind) { ++counters_.commands[static_cast<std::size_t>(kind)]; };
    pos = 0;
    const bool tell = on_worker && !source.list;
    while (pos < data.size()) {
        if (tell) worker_->read_to.store(address_of(source, pos) & ~(kBurst - 1), std::memory_order_release);
        const std::uint8_t* p = data.data() + pos;
        const std::size_t left = data.size() - pos;
        const std::uint8_t op = p[0];
        auto here = [&] { return address_of(source, pos); };
        std::size_t bytes = 0;
        switch (op) {
            case 0x00: {  // NOP: often many, to fill up a block or a list
                bytes = 1;
                for (std::uint64_t eight = 0; left - bytes >= 8; bytes += 8) {
                    std::memcpy(&eight, p + bytes, 8);
                    if (eight != 0) break;
                }
                while (bytes < left && p[bytes] == 0x00) ++bytes;
                counters_.commands[static_cast<std::size_t>(GxCommand::Nop)] += bytes;
                break;
            }
            case 0x08:  // LOAD_CP_REG: register, value
                if (left < 6) return;
                with_address(omissions_, here(), [&] { state_.load_cp(p[1], be32(p + 2)); });
                bytes = 6;
                counted(GxCommand::LoadCpReg);
                break;
            case 0x10: {  // LOAD_XF_REG: count - 1 and address, then the words
                if (left < 5) return;
                const std::uint32_t word = be32(p + 1);
                if ((word >> 16) >= 16) {
                    throw BusError("LOAD_XF_REG at " + hex32(here()) + " with the count field " + hex32(word >> 16) +
                                       " (over 16 words) is not modeled",
                                   here());
                }
                const std::uint32_t words = (word >> 16) + 1;
                bytes = 5 + 4 * std::size_t{words};
                if (left < bytes) return;
                std::array<std::uint32_t, 16> values{};
                for (std::uint32_t i = 0; i < words; ++i) values[i] = be32(p + 5 + 4 * i);
                with_address(omissions_, here(), [&] {
                    state_.load_xf(static_cast<std::uint16_t>(word), std::span(values).first(words));
                });
                counted(GxCommand::LoadXfReg);
                break;
            }
            case 0x20:
            case 0x28:
            case 0x30:
            case 0x38:  // LOAD_INDX_A..D: index, size - 1 and XF address (from the XF arrays in MEM1)
                if (left < 5) return;
                with_address(omissions_, here(), [&] { state_.load_indexed((op >> 3) & 3, be32(p + 1)); });
                bytes = 5;
                counted(GxCommand::LoadIndexed);
                break;
            case 0x40:  // CALL_DL: address, size
                if (left < 9) return;
                if (source.list) {
                    throw BusError("CALL_DL at " + hex32(here()) + " inside the display list at " + hex32(source.base) +
                                       " (the hardware does not nest lists)",
                                   here());
                }
                call_display_list(be32(p + 1), be32(p + 5));
                bytes = 9;
                counted(GxCommand::CallDisplayList);
                break;
            case 0x48:  // INVALIDATE_VTX_CACHE: accepted, no effect (no vertex cache)
                bytes = 1;
                counted(GxCommand::InvalidateVertexCache);
                break;
            case 0x61:  // LOAD_BP_REG: register, 24-bit value
                if (left < 5) return;
                load_bp_reg(p[1], be24(p + 2), here());
                bytes = 5;
                counted(GxCommand::LoadBpReg);
                break;
            default: {
                if ((op & 0xC0) != 0x80) {
                    throw BusError("unknown graphics command opcode " + hex8(op) + " at " + hex32(here()) +
                                       (source.list ? " in the display list at " + hex32(source.base) : " in the FIFO"),
                                   here());
                }
                // A primitive: type in bits 3-6, VAT group in bits 0-2, then the vertex count.
                if (left < 3) return;
                const auto vertex_bytes = state_.vertex_format().vertex_size(op & 7u);
                if (!vertex_bytes) {
                    throw BusError("primitive " + hex8(op) + " at " + hex32(here()) + ": VAT group " +
                                       std::to_string(op & 7u) + " has a color format the hardware does not define",
                                   here());
                }
                const std::uint32_t vertices = be16(p + 1);
                bytes = 3 + std::size_t{vertices} * *vertex_bytes;
                if (left < bytes) return;
                if (raw_sink_.batch) {
                    // The same batches as below.
                    std::size_t consumed = 0, last = 0;
                    std::uint32_t primitives = 0, total_vertices = 0;
                    do {
                        const std::uint32_t count = be16(p + consumed + 1);
                        const auto size = 3 + std::size_t{count} * *vertex_bytes;
                        if (size > left - consumed || (consumed && total_vertices + count > 4096)) break;
                        last = consumed;
                        consumed += size;
                        total_vertices += count;
                        ++primitives;
                    } while (source.list && op < 0xA8 && left - consumed >= 3 && primitives < 256 &&
                             (p[consumed] & 0xC7) == (op & 0xC7) && p[consumed] < 0xA8);
                    with_address(omissions_, here(), [&] {
                        raw_sink_.batch({{p, consumed}, last, *vertex_bytes, static_cast<std::uint8_t>(op & 7u)}, source.list);
                    });
                    counters_.commands[static_cast<std::size_t>(GxCommand::Primitive)] += primitives;
                    counters_.primitives += primitives;
                    counters_.vertices += total_vertices;
                    bytes = consumed;
                    break;
                }
                if (batch_sink_) {
                    // Consecutive triangle commands of one VAT have identical draw state,
                    // normal presence and MEM1. Keep strip/fan boundaries after skipped indices.
                    batch_.clear();
                    ranges_.clear();
                    std::size_t consumed = 0;
                    std::uint32_t total_vertices = 0;
                    {
                        gx::ScopedTimer timer(backend_->profile, &gx::Profile::load_vertices);
                        do {
                            const auto* cmd = p + consumed;
                            const auto count = static_cast<std::uint16_t>(be16(cmd + 1));
                            const auto size = std::size_t{count} * *vertex_bytes;
                            if (size + 3 > left - consumed || (consumed && total_vertices + count > 4096)) break;
                            const auto first = batch_.size();
                            if (!with_address(omissions_, address_of(source, pos + consumed), [&] {
                                    gx::append_vertices(batch_, state_, op & 7u, std::span(cmd + 3, size), count, read_);
                                })) {
                                batch_.erase(batch_.begin() + static_cast<std::ptrdiff_t>(first), batch_.end());
                            }
                            ranges_.push_back({static_cast<std::uint8_t>((*cmd & 0x78) >> 3), batch_.size() - first});
                            consumed += size + 3;
                            total_vertices += count;
                        } while (source.list && op < 0xA8 && left - consumed >= 3 && ranges_.size() < 256 &&
                                 (p[consumed] & 0xC7) == (op & 0xC7) && p[consumed] < 0xA8);
                    }
                    if (!batch_.empty() && batch_.back().has_normal) {
                        const auto& normal = batch_.back().normal;
                        state_.set_last_normal({normal[0], normal[1], normal[2]});
                    }
                    with_address(omissions_, here(), [&] { batch_sink_(ranges_, batch_); });
                    counters_.commands[static_cast<std::size_t>(GxCommand::Primitive)] += ranges_.size();
                    counters_.primitives += ranges_.size();
                    counters_.vertices += total_vertices;
                    bytes = consumed;
                    break;
                }
                if (draw_sink_) {
                    std::vector<gx::LoadedVertex> loaded;
                    with_address(omissions_, here(), [&] {
                        gx::ScopedTimer timer(backend_->profile, &gx::Profile::load_vertices);
                        loaded = gx::load_vertices(state_, op & 7u, std::span(p + 3, bytes - 3),
                                                   static_cast<std::uint16_t>(vertices), read_);
                    });
                    // Dolphin's vertex loader keeps the final raw normal even for draws culled later.
                    if (!loaded.empty() && loaded.back().has_normal) {
                        const auto& normal = loaded.back().normal;
                        state_.set_last_normal({normal[0], normal[1], normal[2]});
                    }
                    draw_sink_(static_cast<std::uint8_t>((op & 0x78) >> 3), static_cast<std::uint8_t>(op & 7u),
                               std::move(loaded));
                }
                counted(GxCommand::Primitive);
                ++counters_.primitives;
                counters_.vertices += vertices;
                break;
            }
        }
        pos += bytes;
    }
}

void GxFifo::call_display_list(std::uint32_t pointer, std::uint32_t raw_size) {
    // OpcodeDecoding's OnDisplayList(address & ~31, size & ~31), then Memmap's
    // GetSpanForAddress (address &= 0x3FFFFFFF): cached and uncached pointers reach MEM1.
    const std::uint32_t address = (pointer & 0x3FFFFFFF) & ~31u, size = raw_size & ~31u;
    if (std::uint64_t{address} + size > read_.size()) {
        throw BusError("display list at " + hex32(pointer) + " (physical " + hex32(address) + "), " + hex32(size) +
                           " bytes, runs past MEM1",
                       address);
    }
    if (deferred_) deferred_->prepare_access(address, size);
    const Source source{true, true, address, 0};
    std::size_t done = 0;
    run_commands(read_.subspan(address, size), source, done);
    if (done != size) {
        if (omissions_ && omissions_->add("a display list that ends inside a command")) return;
        const std::uint32_t at = address + static_cast<std::uint32_t>(done);
        throw BusError("display list at " + hex32(address) + " (" + hex32(size) + " bytes) ends inside the command at " +
                           hex32(at),
                       at);
    }
}

void GxFifo::load_bp_reg(std::uint8_t reg, std::uint32_t value, std::uint32_t at) {
    if (deferred_ && reg == 0x65)  // a palette
        deferred_->prepare_access(state_.bp(0x64) << 5 & 0x01FFFFFF, std::size_t{value >> 10 & 0x7FF} * 32);
    // The state applies the BP mask (Dolphin's LoadBPReg) and stops on an unknown register.
    with_address(omissions_, at, [&] { state_.load_bp(std::uint32_t{reg} << 24 | value); });
    const std::uint32_t stored = state_.bp(reg);
    if (reg == 0x66) ++mem1_epoch_;  // the guest says that it changed textures
    run_bp_effect(reg, stored, at);
    if (bp_sink_ && gx::State::bp_has_side_effect(reg)) bp_sink_(std::uint32_t{reg} << 24 | stored);
}

void GxFifo::run_bp_effect(std::uint8_t reg, std::uint32_t stored, std::uint32_t at) {
    struct Stopped {
        GxFifo& fifo;
        ~Stopped() { fifo.release_gekko(); }
    } stopped{*this};
    if (reg == kBpDrawDone || reg == kBpToken || reg == kBpTokenInt) {
        // The guest may then reuse what was drawn. The Gekko does not have to be still for this.
        if (fence_) fence_();
        wait_loaded();
    }
    if (stops_gekko(reg)) await_gekko();
    switch (reg) {
        case kBpDrawDone:
            if ((stored & 0xFF) != 0x02) {
                if (omissions_ && omissions_->add("BP draw done (0x45) with another value than 2")) return;
                throw BusError("BP draw done (0x45) with the value " + hex32(stored) + " at " + hex32(at) +
                                   " is not modeled",
                               at);
            }
            if (on_worker && finish_signal_ && (pe_ctrl_ & kPeFinishEnable)) {
                ++later_finishes_;
                return;
            }
            finish_signal_ = true;
            update_pe_irq();
            return;
        case kBpToken:
        case kBpTokenInt:
            if (reg == kBpToken && tokens_wait_.load(std::memory_order_acquire)) {
                await_gekko();
                if (!later_tokens_.empty()) {  // it is seen after those
                    later_tokens_.back() = static_cast<std::uint16_t>(stored);
                    return;
                }
            }
            if (on_worker && reg == kBpTokenInt && token_signal_ && (pe_ctrl_ & kPeTokenEnable)) {
                later_tokens_.push_back(static_cast<std::uint16_t>(stored));
                tokens_wait_.store(true, std::memory_order_release);
                return;
            }
            pe_token_.store(static_cast<std::uint16_t>(stored), std::memory_order_release);
            if (reg == kBpTokenInt) {
                token_signal_ = true;
                update_pe_irq();
            }
            return;
        case kBpCopy: efb_copy(stored, at); return;
        default: return;  // drawing state: stored, no effect
    }
}

void GxFifo::efb_copy(std::uint32_t copy, std::uint32_t at) {
    ++mem1_epoch_;
    if (fence_) fence_();
    gx::ScopedTimer timer(backend_->profile, &gx::Profile::efb_copy);
    with_address(omissions_, at, [&] { gx::efb_copy(state_, *backend_, mem1_, copy, at, writes_, deferred_); });
}

// --- CP registers ---

std::uint32_t& GxFifo::fifo_register(std::uint32_t offset) {
    switch (offset & ~3u) {
        case 0x20: return base_;
        case 0x24: return end_;
        case 0x28: return hi_mark_;
        case 0x2C: return lo_mark_;
        case 0x30: return distance_;
        case 0x34: return wptr_;
        case 0x38: return rptr_;
        default: return breakpoint_;  // 0x3C
    }
}

std::optional<std::uint16_t> GxFifo::read_meanwhile(std::uint32_t offset) {
    const std::uint32_t reg = offset & ~3u;
    if (!worker_ || (offset & 1) || (reg != kCpDistance && reg != kCpRptr)) return {};
    auto& w = *worker_;
    auto& seen = w.seen[reg == kCpRptr];
    const int half = offset & 2 ? 1 : 0;
    const auto answer = [&] { return static_cast<std::uint16_t>(half ? seen.value >> 16 : seen.value); };
    if (seen.half_left == half && seen.written == w.written) {
        seen.half_left = -1;
        return answer();
    }
    seen.half_left = -1;
    if (seen.written != w.written) seen.times = 0;
    if (!w.reading || seen.times >= kPolls || w.done.load(std::memory_order_acquire) == w.given) return {};
    if (end_ < base_ || w.wptr < base_ || w.wptr > end_) return {};
    const std::uint32_t size = end_ - base_ + kBurst;
    const auto back = [&](std::uint32_t bytes) { return base_ + (w.wptr - base_ + size - bytes) % size; };
    std::uint32_t rptr = w.read_to.load(std::memory_order_acquire);
    if (rptr < base_ || rptr > end_ || w.unread >= size) return {};
    std::uint32_t distance = (w.wptr - rptr + size) % size;
    // It can be at the rest of a command that began before.
    if (distance > w.unread || distance == 0) rptr = back(distance = w.unread);
    if (distance > size - size / 4) return {};
    seen = {reg == kCpRptr ? rptr : distance, w.written, 1 - half, seen.times + 1};
    return answer();
}

// Whether a read of the CP can be the guest waiting for the GX to be done with its vertices, and
// not only looking at the FIFO: the status, or any other one again with nothing written since.
bool GxFifo::asks_for_idle(std::uint32_t offset) {
    if (!worker_ || offset < kCpFifoFirst || offset > kCpFifoLast) return true;
    auto& before = worker_->asked[(offset - kCpFifoFirst) / 2];
    return std::exchange(before, worker_->written + 1) == worker_->written + 1;
}

std::uint16_t GxFifo::cp_read16(std::uint32_t offset) {
    if (const auto early = read_meanwhile(offset)) return *early;
    sync();
    if (asks_for_idle(offset)) wait_loaded();
    if (offset == kCpStatus) return cp_status();
    if (offset == kCpCtrl) return cp_ctrl_;
    if (offset == kCpClear) return 0;  // Dolphin: MMIO::Constant<u16>(0)
    if (offset == kCpPerfSelect) return perf_select_;
    if (offset >= kCpFifoFirst && offset <= kCpFifoLast && !(offset & 1)) {
        const std::uint32_t value = fifo_register(offset);
        return static_cast<std::uint16_t>((offset & 2) ? value >> 16 : value);
    }
    unmodeled("command processor", kCpBlock, "read", offset);
}

void GxFifo::cp_write16(std::uint32_t offset, std::uint16_t value) {
    sync();
    if (worker_) worker_->seen = {};
    if (offset == kCpCtrl) {
        cp_ctrl_ = value & kCtrlBits;
        // Turning reading on (or a breakpoint off) reads what waits.
        if (worker_ && (cp_ctrl_ & kGpReadEnable) && distance_ != 0 && !at_breakpoint()) start_reading();
        else run_cp();
        return;
    }
    if (offset == kCpClear) {  // accepted, no effect (Dolphin: not emulated; it runs the GPU)
        run_cp();
        return;
    }
    if (offset == kCpPerfSelect) {  // stored, no effect (performance metrics)
        perf_select_ = value & 0x0007;
        return;
    }
    if (offset >= kCpFifoFirst && offset <= kCpFifoLast && !(offset & 1)) {
        std::uint32_t& reg = fifo_register(offset);
        if (offset & 2) reg = (reg & 0xFFFFu) | std::uint32_t{static_cast<std::uint16_t>(value & kHiMask)} << 16;
        else reg = (reg & 0xFFFF0000u) | (value & kLoMask);
        if (offset == kCpDistanceHi) run_cp();  // Dolphin runs the GPU here
        else update_cp_irq();
        return;
    }
    unmodeled("command processor", kCpBlock, "write", offset);  // STATUS is read-only
}

std::uint32_t GxFifo::CpRegs::read32(std::uint32_t offset) {
    unmodeled("command processor", kCpBlock, "32-bit read (its registers are 16 bits)", offset);
}
void GxFifo::CpRegs::write32(std::uint32_t offset, std::uint32_t) {
    unmodeled("command processor", kCpBlock, "32-bit write (its registers are 16 bits)", offset);
}

// --- Pixel engine ---

void GxFifo::update_pe_irq() {
    pi_.set_cause(Pi::kPeToken, token_signal_ && (pe_ctrl_ & kPeTokenEnable));
    pi_.set_cause(Pi::kPeFinish, finish_signal_ && (pe_ctrl_ & kPeFinishEnable));
}

bool GxFifo::answering_pe() const {
    return worker_ && ((token_signal_ && (worker_->reading || (pe_ctrl_ & kPeTokenEnable))) ||
                       (finish_signal_ && (worker_->reading || (pe_ctrl_ & kPeFinishEnable))));
}

std::uint16_t GxFifo::pe_read16(std::uint32_t offset) {
    if (!answering_pe()) sync();
    if (offset <= kPeConfigLast && !(offset & 1)) return pe_config_[offset / 2];
    if (offset == kPeCtrl) return pe_ctrl_;
    if (offset == kPeToken) {
        if (worker_) submit();  // it may be asking until the token it wants comes
        return pe_token_.load(std::memory_order_acquire);
    }
    unmodeled("pixel engine", kPeBlock, "read", offset);  // bounding box, performance counters
}

void GxFifo::pe_write16(std::uint32_t offset, std::uint16_t value) {
    if (offset != kPeCtrl || !answering_pe()) sync();
    if (offset <= kPeConfigLast && !(offset & 1)) {
        pe_config_[offset / 2] = value;  // Z/alpha configuration: stored, no effect (drawing only)
        return;
    }
    if (offset == kPeCtrl) {
        if (value & kPeTokenAck) token_signal_ = false;
        if (value & kPeFinishAck) finish_signal_ = false;
        pe_ctrl_ = value & (kPeTokenEnable | kPeFinishEnable);
        update_pe_irq();
        if (!finish_signal_ && later_finishes_) {
            --later_finishes_;
            finish_signal_ = true;
        }
        if (!token_signal_ && !later_tokens_.empty()) {
            pe_token_.store(later_tokens_.front(), std::memory_order_release);
            later_tokens_.pop_front();
            tokens_wait_.store(!later_tokens_.empty(), std::memory_order_release);
            token_signal_ = true;
        }
        update_pe_irq();
        return;
    }
    unmodeled("pixel engine", kPeBlock, "write", offset);  // the token is read-only
}

std::uint32_t GxFifo::PeRegs::read32(std::uint32_t offset) {
    unmodeled("pixel engine", kPeBlock, "32-bit read (its registers are 16 bits)", offset);
}
void GxFifo::PeRegs::write32(std::uint32_t offset, std::uint32_t) {
    unmodeled("pixel engine", kPeBlock, "32-bit write (its registers are 16 bits)", offset);
}

// --- The EFB window ---

namespace {
constexpr std::uint32_t kPeAlphaRead = 0x08;
constexpr std::uint32_t kEfbDepth = 1u << 22, kEfbBeyond = 1u << 23;
gx::Rect efb_pixel(std::uint32_t offset) {
    return {static_cast<int>(offset >> 2 & 0x3FF), static_cast<int>(offset >> 12 & 0x3FF), 1, 1};
}
bool in_efb(std::uint32_t offset) {
    const auto at = efb_pixel(offset);
    return !(offset & kEfbBeyond) && at.x < gx::kEfbWidth && at.y < gx::kEfbHeight;
}
constexpr std::uint64_t kPeekFields = 6;  // how long a value serves
constexpr int kPeekNear = 16;             // and how far away, in pixels
constexpr std::size_t kMostPeeks = 64;
std::uint32_t swap_red_blue(std::uint32_t c) { return (c & 0xFF00FF00) | (c >> 16 & 0xFF) | (c & 0xFF) << 16; }
}  // namespace

std::uint32_t GxFifo::efb_pixel_value(gx::Rect at, bool depth) {
    std::uint32_t value = 0;
    const auto read = [&] {
        if (depth) backend_->read_depth(at, {&value, 1});
        else backend_->read_color(at, {&value, 1});
    };
    if (!deferred_) {
        read();
        return value;
    }
    std::erase_if(peeks_, [&](const Peek& p) { return fields_ - p.field > kPeekFields; });
    Peek* nearest = nullptr;
    int least = kPeekNear + 1;
    for (auto& p : peeks_) {
        const int away = std::max(std::abs(p.x - at.x), std::abs(p.y - at.y));
        if (p.depth == depth && away < least) nearest = &p, least = away;
    }
    if (!nearest) {
        read();
        if (peeks_.size() < kMostPeeks) peeks_.push_back({at.x, at.y, depth, value, fields_, nullptr});
        return value;
    }
    auto& p = *nearest;
    if (p.next) {
        if (const auto got = p.next->load(std::memory_order_acquire); got & gx::Backend::kPixelReady) {
            p.value = static_cast<std::uint32_t>(got);
            p.next.reset();
        }
    }
    if (!p.next) {
        auto next = std::make_shared<std::atomic<std::uint64_t>>(0);
        if (backend_->fetch_pixel(at.x, at.y, depth, next)) {
            p.next = std::move(next);
            p.x = at.x, p.y = at.y;
        } else {
            read();
            p.value = value;
        }
    }
    p.field = fields_;
    return p.value;
}

std::uint32_t GxFifo::efb_read(std::uint32_t offset) {
    if (!in_efb(offset)) return 0;
    sync();
    const auto format = static_cast<gx::EfbFormat>(state_.bp(0x43) & 7);
    std::uint32_t value = efb_pixel_value(efb_pixel(offset), (offset & kEfbDepth) != 0);  // a color as ABGR
    if (offset & kEfbDepth) return format == gx::EfbFormat::RGB565_Z16 ? value >> 8 : value;
    const auto each = [&value](unsigned r, unsigned g, unsigned b, unsigned a) {
        const auto keep = [&value](unsigned shift, unsigned bits) {
            const std::uint32_t c = value >> shift & 0xFF, top = c >> (8 - bits) << (8 - bits);
            return (top | top >> bits) << shift;
        };
        value = keep(0, r) | keep(8, g) | keep(16, b) | keep(24, a);
    };
    if (format == gx::EfbFormat::RGBA6_Z24) each(6, 6, 6, 6);
    else value |= 0xFF000000;
    if (format == gx::EfbFormat::RGB565_Z16) each(5, 6, 5, 8);
    value = swap_red_blue(value);
    switch (pe_config_[kPeAlphaRead / 2] & 3) {
        case 0: return value & 0x00FFFFFF;
        case 1: return value | 0xFF000000;
        default: return value;
    }
}

void GxFifo::efb_write(std::uint32_t offset, std::uint32_t value) {
    if (!in_efb(offset)) return;
    sync();
    const bool depth = (offset & kEfbDepth) != 0;
    const bool z16 = (state_.bp(0x43) & 7) == static_cast<std::uint32_t>(gx::EfbFormat::RGB565_Z16);
    const std::uint32_t z = z16 ? (value & 0xFFFF) << 8 | (value >> 8 & 0xFF) : value & 0xFFFFFF;
    backend_->clear(efb_pixel(offset), swap_red_blue(value), z, !depth, !depth, depth);
}

std::uint16_t GxFifo::EfbWindow::read16(std::uint32_t offset) { unmodeled("EFB window", 0x08000000, "16-bit read", offset); }
void GxFifo::EfbWindow::write16(std::uint32_t offset, std::uint16_t) { unmodeled("EFB window", 0x08000000, "16-bit write", offset); }

}  // namespace ezy::gc
