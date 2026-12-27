#include "gc/dsp_zelda.hpp"

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <string>

#include "gc/gekko/gekko.hpp"
#include "gc/memory.hpp"

namespace ezy::gc {

namespace {
// The CPU->DSP mailbox's low half: where a mail lands (an error's address).
constexpr std::uint32_t kMailbox = Memory::mmio_block_base(MmioBlock::Dsp) + 0x02;

// The task mails every SDK DSP task sends (Dolphin's UCodes.h), and the Zelda microcode's.
constexpr std::uint32_t kDspInit = 0xDCD10000, kDspSync = 0xDCD10004, kDspFrameEnd = 0xDCD10005;
constexpr std::uint32_t kLightHandshake = 0x88881111;
constexpr std::uint32_t kHandshake = 0xF3551111, kAck = 0xF3550000;
constexpr std::uint32_t kFrameEndPrefix = 0xCDD10000;

std::string hex32(std::uint32_t value) {
    char b[11];
    std::snprintf(b, sizeof b, "0x%08X", value);
    return b;
}

[[noreturn]] void unmodeled(const std::string& what) {
    throw BusError("DSP microcode (Zelda): " + what + " is not modeled", kMailbox);
}
}  // namespace

const ZeldaMicrocode::Version ZeldaMicrocode::kVersions[] = {
    {.crc = kCrc, .loud = true},                            // Double Dash, Four Swords, Pikmin 2
    {.crc = 0x86840740},                                    // The Wind Waker
    {.crc = 0x6CA33A6D, .render_words = 5, .loud = true},   // Twilight Princess, Jungle Beat
    {.crc = 0x6C3F6F94, .render_words = 5, .loud = true},   // on the Wii: Twilight Princess
    {.crc = 0xD643001F, .render_words = 5, .loud = true},   // Super Mario Galaxy 1 and 2, Jungle Beat
    {.crc = 0xB7EB9A9C, .render_words = 5, .loud = true},   // New Play Control! Pikmin
    {.crc = 0xEAEB38CC, .render_words = 5, .loud = true},   // New Play Control! Pikmin 2
    {.crc = 0x56D36052, .sync_per_frame = true},            // Super Mario Sunshine
    {.crc = 0x267FD05A, .sync_per_frame = true},            // Pikmin (Europe)
    {.crc = 0x4BE6A5CB, .light = true, .words_0c = 1},      // Pikmin, Animal Crossing
    {.crc = 0xDF059F68, .light = true, .words_0c = 1},      // Pikmin (demo)
    {.crc = 0x42F64AC4, .light = true, .words_0c = 2},      // Luigi's Mansion
};

bool ZeldaMicrocode::known(std::uint32_t crc) {
    return std::ranges::any_of(kVersions, [&](const Version& v) { return v.crc == crc; });
}

void ZeldaMicrocode::start(std::uint32_t crc) {
    version_ = std::ranges::find(kVersions, crc, &Version::crc);
    if (version_ == std::end(kVersions)) unmodeled("version " + hex32(crc));
    state_ = MailState::Waiting;
    command_.clear();
    command_words_left_ = 0;
    pending_.clear();
    can_execute_ = true;
    voices_per_frame_ = frames_ = frame_ = synced_voices_ = voice_ = 0;
    voice_flags_.fill(0);
    mixer_.start(version_->loud);
    if (version_->light) return send_(kLightHandshake, false);
    send_(kDspInit, true);
    send_(kHandshake, false);
}

void ZeldaMicrocode::receive_light(std::uint32_t mail) {
    if (rendering()) {
        if (mail) unmodeled("sync mail " + hex32(mail));
        voice_flags_.fill(0xFFFF);
        mix_voices(voices_per_frame_);
        end_frame();
        interrupt_();
        if (!rendering()) run_pending_commands();
        return;
    }
    if (state_ == MailState::WritingCommand) {
        command_.push_back(mail);
        --command_words_left_;
    } else {
        const std::uint32_t command = mail >> 24 & 0x7F;
        if (!(mail & 0x80000000)) unmodeled("mail " + hex32(mail));
        if (command == 0x03) return;  // back to waiting, with no answer
        command_ = {mail};
        switch (command) {
            case 0x00: command_words_left_ = 0; break;
            case 0x01: command_words_left_ = 4; break;
            case 0x02: command_words_left_ = 2; break;
            case 0x0C: command_words_left_ = version_->words_0c; break;
            default: unmodeled("command " + hex32(mail));
        }
    }
    state_ = command_words_left_ ? MailState::WritingCommand : MailState::Waiting;
    if (command_words_left_) return;
    pending_.push_back(std::move(command_));
    command_.clear();
    run_pending_commands();
}

void ZeldaMicrocode::receive(std::uint32_t mail) {
    if (version_->light) return receive_light(mail);
    switch (state_) {
        case MailState::Waiting:
            if (mail & 0x80000000) {
                if ((mail & 0xFFFF0000) != kFrameEndPrefix || (mail & 0xFFFF) != 3) unmodeled("mail " + hex32(mail));
                can_execute_ = true;  // the CPU took the frame end: go on
                run_pending_commands();
            } else if ((mail & 0xFFFF) == 0) {
                if (!rendering()) unmodeled("sync mail " + hex32(mail) + " with no rendering in progress");
                state_ = MailState::Sync;
            } else if ((mail >> 16) == 0) {
                command_.clear();
                command_words_left_ = mail;
                state_ = MailState::WritingCommand;
            } else {
                unmodeled("mail " + hex32(mail));
            }
            return;
        case MailState::Sync:
            if (version_->sync_per_frame) {  // half of the skip flags
                voice_flags_[0] = static_cast<std::uint16_t>(mail >> 16);
                voice_flags_[1] = static_cast<std::uint16_t>(mail);
                state_ = MailState::SecondSync;
                return;
            }
            // Voices up to the end of this group may be rendered; the skip flags (low half)
            // pick which ones are mixed.
            voice_flags_[(mail >> 16) & 0xF] = static_cast<std::uint16_t>(mail);
            synced_voices_ = (((mail >> 16) & 0xF) + 1) << 4;
            state_ = MailState::Waiting;
            render();
            return;
        case MailState::SecondSync:
            voice_flags_[2] = static_cast<std::uint16_t>(mail >> 16);
            voice_flags_[3] = static_cast<std::uint16_t>(mail);
            state_ = MailState::Waiting;
            synced_voices_ = voices_per_frame_;
            render();
            return;
        case MailState::WritingCommand:
            command_.push_back(mail);
            if (--command_words_left_ == 0) {
                pending_.push_back(std::move(command_));
                command_.clear();
                state_ = MailState::Waiting;
                run_pending_commands();
            }
            return;
    }
}

void ZeldaMicrocode::ack(std::uint16_t sync) {
    if (version_->light) return send_(0x80000062u + 2u * (sync >> 8 & 0x7F), false);
    send_(kDspSync, true);
    send_(kAck | sync, false);
}

void ZeldaMicrocode::run_pending_commands() {
    while (!pending_.empty() && !rendering() && can_execute_) {
        const std::vector<std::uint32_t> words = std::move(pending_.front());
        pending_.pop_front();
        const std::uint32_t cmd = words[0];
        const auto sync = static_cast<std::uint16_t>(cmd >> 16);
        switch ((cmd >> 24) & 0x7F) {
            case 0x00:
            case 0x03:
            case 0x0A:
            case 0x0B:
            case 0x0C:
            case 0x0D:
            case 0x0F: ack(sync); break;  // no effect here (no GBA crypto)
            case 0x0E:
                if (words.size() > 1) mixer_.set_sample_base(words[1]);
                ack(sync);
                break;
            case 0x01:
                if (words.size() != 5) unmodeled("setup command " + hex32(cmd) + " of " + std::to_string(words.size()) + " words");
                voices_per_frame_ = cmd & 0xFFFF;
                mixer_.set_up(words[1], words[2], words[3], words[4]);
                ack(sync);
                break;
            case 0x02:
                if (words.size() != version_->render_words) unmodeled("render command " + hex32(cmd) + " of " + std::to_string(words.size()) + " words");
                frames_ = (cmd >> 16) & 0xFF;
                frame_ = 0;
                voice_ = 0;
                mixer_.set_output(static_cast<std::uint16_t>(cmd), words[1], words[2]);
                if (version_->light) ack(static_cast<std::uint16_t>(frames_));
                else render();
                break;
            default: unmodeled("command " + hex32(cmd));
        }
    }
}

void ZeldaMicrocode::mix_voices(std::uint32_t end) {
    if (voice_ == 0) mixer_.begin_frame();
    end = std::min({end, voices_per_frame_, static_cast<std::uint32_t>(voice_flags_.size() * 16)});
    for (; voice_ < end; ++voice_)
        if (voice_flags_[voice_ / 16] >> (15 - voice_ % 16) & 1) mixer_.add_voice(voice_);
}

void ZeldaMicrocode::end_frame() {
    mixer_.end_frame();
    synced_voices_ = voice_ = 0;
    ++frame_;
}

// Dolphin's RenderAudio: each frame goes as far as the synced voices, and
// waits for the next sync mail when it is not whole yet.
void ZeldaMicrocode::render() {
    if (!rendering()) return;
    while (frame_ < frames_) {
        if (synced_voices_) mix_voices(synced_voices_);
        if (synced_voices_ < voices_per_frame_) return;  // the next sync lets it go on
        ack(static_cast<std::uint16_t>(0xFF00 | frame_));
        end_frame();
    }
    send_(kDspFrameEnd, true);  // DONE_RENDERING
    can_execute_ = false;        // until the CPU's 0xCDD10003
}

}  // namespace ezy::gc
