#pragma once

#include "gc/mem1_writes.hpp"

#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <vector>

#include "gc/dsp_ax.hpp"
#include "gc/dsp_zelda.hpp"
#include "gc/mmio.hpp"
#include "gc/wii/dsp_ax_wii.hpp"

namespace ezy::gc {

class Ai;
class Pi;
class Scheduler;

// The DSP interface at 0x0C005000 (design, "Periféricos": Interfaz DSP): the two mailboxes,
// the control register, ARAM (16 MiB) and its DMA, the AI DMA, and a minimal HLE of the DSP
// itself. Offsets, bit layouts and timings from Dolphin's Core/HW/DSP.cpp and DSPHLE/
// (DSPHLE.cpp, MailHandler.cpp, UCodes/ROM.cpp, UCodes/INIT.cpp; master, read on 2026-11-23)
// and YAGCD's "DSP Interface". The registers are 16 bits; a 32-bit access at a 4-aligned
// offset is the high half at the offset, then the low half (Dolphin's ReadToSmaller/
// WriteToSmaller). Any offset not listed throws BusError.
//   0x00/0x02 mailbox CPU->DSP, high/low. Writing the low half sends the mail; the HLE takes
//             it at once, so bit 15 of the high half reads 0 again (Dolphin's HLE).
//   0x04/0x06 mailbox DSP->CPU, read-only. A mail is pending while bit 15 of the high half is
//             set; reading the low half takes it (Dolphin's CMailHandler). While the DSP is
//             halted, mails stay queued and the reads repeat the last one, its bit 15 clear.
//   0x0A      control: RES 0 (reset: done at once, reads 0; also stops the AI DMA, as
//             Dolphin: only its control register, the blocks left keep their count), PIINT 1
//             (the CPU interrupts the DSP: taken at once by a running microcode, reads 0, no
//             effect; with the ROM or the init code running it throws),
//             HALT 2, AID 3, AID mask 4, ARINT 5, ARINT mask 6, DSPINT 7,
//             DSPINT mask 8 (the interrupt bits clear when written 1), DMA busy 9 (read-only:
//             an ARAM DMA runs), INITCODE 10, INIT 11. Bits 12-15 throw. Reset value: HALT |
//             INIT (0x0804, Dolphin's DSPHLE::Initialize). DSP cause to the PI: any of the
//             three interrupt bits with its mask (the bit to its left).
//   0x12 AR_INFO (write mask 0x007F), 0x1A AR_REFRESH (0x07FF; 156 at reset): stored, no
//   effect (ARAM is always 16 MiB here). 0x16 AR_MODE reads 1 (the ARAM controller is ready,
//   which ARInit waits on); no bit of it is writable (Dolphin's WMASK_NONE).
//   0x20/0x22 ARAM DMA main-memory address (high masked 0x03FF, low 0xFFE0), 0x24/0x26 the
//             ARAM address (same masks), 0x28/0x2A the count (bit 31: 1 = ARAM -> main
//             memory; the high half keeps 0x83FF, the low half drops bits 0-4). Writing 0x2A
//             (or 0x28 as a 32-bit write, all or nothing) starts the DMA: the copy is
//             immediate, the addresses advance and the count drops to 0; the busy bit stays up
//             and ARINT comes (count / 32) * 246 CPU cycles later (Dolphin's hardware
//             measurement; EventType::ArDma). ARAM addresses from 16 MiB on are the expansion
//             port, with nothing on it: writes are dropped and reads give zeros (Dolphin's
//             empty HSP; the SDK's __ARChecksize probes 0x01000000+ to find the size, so a stop
//             there would break every game). A main-memory range past MEM1 throws.
//   0x30/0x32 AI DMA start address (masks as above), 0x36 AI DMA control: bit 15 enable,
//             bits 0-14 the length in 32-byte blocks, 0x3A blocks left (read-only, zero-based
//             as Dolphin). Enabling latches start and length; 200 cycles later AID rises
//             (Dolphin: "for now we will just push it to 200 cycles"; EventType::AiDmaStart).
//             One block (8 stereo samples) is consumed every 8 samples of the AI's DMA rate
//             (121,500 cycles at 32 kHz; EventType::AiDmaBlock); when the buffer runs out the
//             registers are latched again and AID rises. A buffer past MEM1 throws when it is
//             latched. The samples it plays can be collected (collect_samples()).
//
// The DSP HLE (Dolphin's DSPHLE): a reset starts the DSP ROM, which queues 0x8071FEED (no
// interrupt: __DSP_boot_task polls for it). Clearing INIT (the SDK's __OSInitAudioSystem)
// runs the init code the CPU DMAed to ARAM: INITCODE reads 1 for 130 time-base ticks (1,560
// CPU cycles) and the code queues 0x80544348 (Dolphin's INITUCode). Either program's mail
// queue is emptied when it starts. The ROM answers a mail outside its upload protocol with
// 0xFEEE0000 | the mail's low half, and takes the SDK's microcode upload (__DSP_boot_task):
// 0x80F3A001 then the main-memory address of IRAM, 0x80F3C002 the IRAM address, 0x80F3A002 the
// IRAM length, 0x80F3B002 the DRAM length, 0x80F3D001 the start vector, which boots it (see
// microcode()). The booted microcode is identified as Dolphin's UCodeFactory does, by the
// HashEctor CRC of its IRAM image in main memory; the SDK's AX (AxMicrocode, dsp_ax.hpp) and
// Nintendo EAD's (ZeldaMicrocode, dsp_zelda.hpp) are modeled, and any other stops emulation at the mail that boots it, naming the CRC. From
// then on the microcode takes the mails (every one is still logged).
//
// DSP->CPU mails can carry the DSP interrupt (Dolphin's CMailHandler::PushMail): DSPINT rises
// when such a mail becomes the first pending one (at once if none is pending, otherwise when
// the CPU reads the mail before it).
class Dsp final : public MmioHandler {
public:
    void set_mem1_writes(Mem1Writes writes) {
        writes_ = writes;
        ax_.set_mem1_writes(writes);
        ax_wii_.set_mem1_writes(writes);
        zelda_.set_mem1_writes(writes);
    }
    static constexpr std::uint32_t kAramSize = 0x01000000;
    static constexpr std::uint64_t kAramCyclesPer32Bytes = 246;
    static constexpr std::uint64_t kAiDmaStartCycles = 200;
    static constexpr std::size_t kMailLogSize = 256;

    // What __DSP_boot_task uploaded (Dolphin's ROMUCode fields).
    struct MicrocodeUpload {
        std::uint32_t iram_mmem_address = 0;  // where the IRAM image is in main memory
        std::uint16_t iram_address = 0, iram_length = 0, dram_length = 0, init_vector = 0;
        std::uint32_t crc = 0;  // Dolphin's HashEctor of the IRAM image (its microcode id)
    };
    // Dolphin's HashEctor (Common/Hash.cpp): crc ^= byte, then crc rotated left by 3, from 0.
    [[nodiscard]] static std::uint32_t microcode_crc(std::span<const std::uint8_t> image);

    // `mem1` is MEM1 in guest order; raises Pi::kDsp on `pi`; the AI DMA plays at `ai`'s rate.
    Dsp(Scheduler& scheduler, Pi& pi, std::span<std::uint8_t> mem1, const Ai& ai);
    // The microcode HLE's mail callback points at this object: no copies, no moves.
    Dsp(const Dsp&) = delete;
    Dsp& operator=(const Dsp&) = delete;

    // Handlers of EventType::ArDma, AiDmaStart and AiDmaBlock (due at `when`).
    void on_aram_dma_done();
    void on_ai_dma_start();
    void on_ai_dma_block(std::uint64_t when);
    // Handler of EventType::DspMail.
    void on_mail_due();

    // What the AI DMA plays, while on: pairs of left and right, at the AI's DMA rate, until
    // cleared. Off at the start.
    void collect_samples(bool on) { collect_ = on; }
    [[nodiscard]] std::span<const std::int16_t> samples() const { return samples_; }
    void clear_samples() { samples_.clear(); }

    [[nodiscard]] std::span<std::uint8_t> aram() { return aram_; }
    [[nodiscard]] std::span<const std::uint8_t> aram() const { return aram_; }
    // Mails CPU->DSP since the boot (for Stats), the last kMailLogSize of them, oldest first,
    // and the microcode the ROM booted, if any.
    [[nodiscard]] std::uint64_t mails_received() const { return mails_; }
    [[nodiscard]] const std::deque<std::uint32_t>& mail_log() const { return mail_log_; }
    [[nodiscard]] const std::optional<MicrocodeUpload>& microcode() const { return microcode_; }

    std::uint16_t read16(std::uint32_t offset) override;
    std::uint32_t read32(std::uint32_t offset) override;
    void write16(std::uint32_t offset, std::uint16_t value) override;
    void write32(std::uint32_t offset, std::uint32_t value) override;

private:
    enum class Program : std::uint8_t { Rom, InitCode, Microcode };

    void write_control(std::uint16_t value);
    void start_program(Program program);
    void receive_mail(std::uint32_t mail);
    void boot_microcode();
    // Queues a mail to the CPU; `interrupt`: with DSPINT (see the class comment).
    void push_mail(std::uint32_t mail, bool interrupt = false);
    void raise_dsp_interrupt();
    // Throws if an ARAM DMA with this count register would run past MEM1.
    void check_aram_dma(std::uint32_t count_register) const;
    void start_aram_dma();
    void latch_ai_dma();  // loads the AI DMA's block count (throws if the buffer leaves MEM1)
    [[nodiscard]] std::uint64_t ai_block_cycles() const;
    void update_irq();
    [[nodiscard]] bool halted() const;

    Scheduler& sched_;
    Pi& pi_;
    std::span<std::uint8_t> mem1_;
    Mem1Writes writes_;
    const Ai& ai_;
    // On the Wii there is none: the same transfers go to and from MEM2.
    std::vector<std::uint8_t> aram_storage_;
    std::span<std::uint8_t> aram_;
    std::uint16_t high_mask_;  // of an address in main memory

    std::uint16_t control_;
    std::uint64_t init_code_done_ = 0;  // when INITCODE reads 0 again

    // Mailboxes.
    std::uint32_t mail_to_dsp_ = 0;
    struct OutMail {
        std::uint32_t mail;
        bool interrupt_after_read;  // DSPINT rises once the CPU has read this one
    };
    std::deque<OutMail> mails_out_;  // DSP -> CPU, oldest first
    std::uint32_t last_mail_out_ = 0;
    std::uint64_t mails_ = 0;
    std::deque<std::uint32_t> mail_log_;

    // The HLE.
    Program program_ = Program::Rom;
    std::uint32_t rom_parameter_ = 0;  // the upload mail whose value comes next (0: none)
    MicrocodeUpload upload_;
    std::optional<MicrocodeUpload> microcode_;
    ZeldaMicrocode zelda_;
    AxMicrocode ax_;
    wii::AxWiiMicrocode ax_wii_;
    enum class Runs : std::uint8_t { Zelda, Ax, AxWii } runs_ = Runs::Zelda;  // which of them is the microcode
    std::uint32_t mail_due_ = 0;    // what EventType::DspMail sends

    // ARAM controller and DMA.
    std::uint16_t ar_info_ = 0, ar_refresh_ = 156;
    static constexpr std::uint16_t ar_mode_ = 1;  // read-only: the ARAM controller is ready
    std::uint32_t ar_mm_ = 0, ar_ar_ = 0, ar_count_ = 0;

    // AI DMA.
    std::uint32_t ai_start_ = 0;
    std::uint16_t ai_control_ = 0;
    std::uint16_t ai_blocks_left_ = 0;
    std::uint32_t ai_at_ = 0;  // the block playing
    bool collect_ = false;
    std::vector<std::int16_t> samples_;
};

}  // namespace ezy::gc
