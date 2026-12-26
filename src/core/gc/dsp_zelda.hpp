#pragma once

#include "gc/dsp_zelda_mixer.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <span>
#include <vector>

namespace ezy::gc {

// The mail protocol of Nintendo EAD's JAudio "Zelda" microcode, in the versions its games use
// (Version, below). First that of MKDD, CRC
// 0x2FCDF1EC (Dolphin's Core/HW/DSPHLE/UCodes/Zelda.cpp, UCodes.cpp and UCodes.h: flags
// MAKE_DOLBY_LOUDER, so the default protocol, neither LIGHT_PROTOCOL nor SYNC_PER_FRAME;
// checked against Dolphin master by the Task 7 review on 2026-11-23, and against what MKDD's
// own SDK and JAudio code send and wait for). The protocol is followed mail for mail, so the CPU gets every
// answer when Dolphin's HLE would give it, and ZeldaMixer mixes the voices as they are synced.
// Every mail or command this does not model throws BusError at the mailbox.
//
// Start (ZeldaUCode::Initialize): DSP_INIT 0xDCD10000 with the DSP interrupt, then the
// handshake 0xF3551111.
//
// Mails from the CPU (HandleMailDefault), while waiting:
//   0x0000nnnn, n != 0  a command of n words follows (the next n mails).
//   0x00000000          a sync follows: the next mail is group << 16 | skip flags, which lets
//                       the rendering go on up to voice (group + 1) * 16, and mixes those of the
//                       group whose flag (bit 15 for the first) is set (RENDERING state; with
//                       no rendering in progress the real microcode halts: a stop here).
//   0xCDD1000x          after a frame end: 3 = go on (commands run again); 0 = halt, 1 = a new
//                       microcode follows, 2 = back to the DSP ROM (not modeled: stops).
// Commands run once complete, unless a rendering is in progress or a frame end is waiting for
// its 0xCDD10003; then they queue. Each is acknowledged with DSP_SYNC 0xDCD10004 (with the DSP
// interrupt) and 0xF3550000 | the command word's high half (SendCommandAck STANDARD), except
// command 02. By the command word's bits 24-30:
//   00, 03, 0A, 0B, 0F  no effect; 0C, 0D: their parameters are not used here.
//   0E  (2 words) on the Wii, which has no ARAM: where in main memory the samples' addresses start.
//   01  setup (5 words): voices per frame = the low half; then the VPB base, the coefficient
//       tables, the AFC coefficients and the reverb PB base.
//   02  render (3 words) (bits 16-23) frames: volume, then the left and right output buffers. For each
//       frame, once the syncs reach the voices per frame: DSP_SYNC and 0xF355FF00 | the frame;
//       after the last, DSP_FRAME_END 0xDCD10005 with the DSP interrupt.
//   04-09 crash the real microcode, and the rest do not exist: they stop emulation, as does an
//   01 or 02 of another length (the real microcode's command buffer would lose its place).
//
// The other versions (the flags of Dolphin's Zelda.cpp):
//   Twilight Princess: a render command has two words more.
//   Sunshine and the European Pikmin: a sync is followed by two mails, twice a frame, with the
//       skip flags of 64 voices in all; the frame is rendered after the second pair.
//   The light protocol (Luigi's Mansion, Pikmin, Animal Crossing) greets with 0x88881111. Its
//       mails carry no interrupts, commands start without a count, and an answer is
//       0x80000062 + 2 * the command. A render command is answered at once, and then each mail
//       of 0 renders a frame, which only raises the DSP interrupt.
class ZeldaMicrocode {
public:
    [[nodiscard]] static bool known(std::uint32_t crc);
    // Sends a mail to the CPU, with the DSP interrupt when `interrupt` (Dsp::push_mail).
    using Send = std::function<void(std::uint32_t mail, bool interrupt)>;
    // Raises the DSP interrupt alone.
    using Interrupt = std::function<void()>;
    static constexpr std::uint32_t kCrc = 0x2FCDF1EC;

    ZeldaMicrocode(std::span<std::uint8_t> mem1, std::span<const std::uint8_t> aram, Send send, Interrupt interrupt)
        : send_(std::move(send)), interrupt_(std::move(interrupt)), mixer_(mem1, aram) {}

    void set_mem1_writes(Mem1Writes writes) { mixer_.set_mem1_writes(writes); }

    // The microcode starts running (the DSP ROM booted it): the state is reset and it greets.
    void start(std::uint32_t crc = kCrc);
    // A mail from the CPU.
    void receive(std::uint32_t mail);

private:
    enum class MailState : std::uint8_t { Waiting, Sync, SecondSync, WritingCommand };
    struct Version {
        std::uint32_t crc;
        bool light = false;
        bool sync_per_frame = false;
        std::uint8_t render_words = 3;
        std::uint8_t words_0c = 0;  // light: the mails after a command 0C
        bool loud = false;          // ZeldaMixer::start
    };
    static const Version kVersions[];
    void receive_light(std::uint32_t mail);

    void run_pending_commands();
    void render();
    // Mixes the current frame's voices up to `end`, those with their flag set.
    void mix_voices(std::uint32_t end);
    void end_frame();
    void ack(std::uint16_t sync);
    [[nodiscard]] bool rendering() const { return frame_ != frames_; }

    Send send_;
    Interrupt interrupt_;
    const Version* version_ = nullptr;
    MailState state_ = MailState::Waiting;
    std::vector<std::uint32_t> command_;          // the command being received
    std::uint32_t command_words_left_ = 0;
    std::deque<std::vector<std::uint32_t>> pending_;  // complete commands not run yet
    bool can_execute_ = true;                     // false from a frame end to its 0xCDD10003
    std::uint32_t voices_per_frame_ = 0;          // command 01
    std::uint32_t frames_ = 0, frame_ = 0;        // command 02: frames asked for, the current one
    std::uint32_t synced_voices_ = 0;             // voices of the current frame the CPU synced
    std::uint32_t voice_ = 0;                     // the next voice of the current frame
    std::array<std::uint16_t, 16> voice_flags_{};  // per 16 voices, from bit 15: mix it
    ZeldaMixer mixer_;
};

}  // namespace ezy::gc
